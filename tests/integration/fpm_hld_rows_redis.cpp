// Actual Redis/ProducerStateTable durability and schema check. No SAI/DVS.
#include "fpmsyncd/routesync.h"
#include "fpmsyncd/fpm/fpm.h"
#include "lib/fpm_protection_ids.h"
#include "dbconnector.h"
#include "consumerstatetable.h"
#include "logger.h"
#include <arpa/inet.h>
#include <cassert>
#include <iostream>
#include <memory>

using namespace swss;

void member(RouteSync &sync, RedisPipeline &pipeline, uint32_t id)
{
    struct { nlmsghdr h; l2_nhg_member_msg body; } frame{};
    frame.h.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP;
    frame.h.nlmsg_len = NLMSG_LENGTH(sizeof(frame.body));
    frame.body.l2nm_nh_id = id; frame.body.l2nm_type = 1; frame.body.l2nm_family = AF_INET;
    assert(inet_pton(AF_INET, "10.0.0.3", &frame.body.l2nm_remote_vtep) == 1);
    frame.body.l2nm_router_mac[0] = 2; frame.body.l2nm_router_mac[5] = 3;
    sync.onMsgRaw(&frame.h); pipeline.flush();
}
void group(RouteSync &sync, RedisPipeline &pipeline, uint32_t id, uint32_t nh = 0)
{
    l2_nhg_group_msg body{}; body.l2ng_nhg_id=id; body.l2ng_count=nh ? 1 : 0;
    l2_nhg_member_msg entry{}; entry.l2nm_nh_id=nh; entry.l2nm_type=1; entry.l2nm_family=AF_INET;
    assert(inet_pton(AF_INET,"10.0.0.3",&entry.l2nm_remote_vtep)==1);
    entry.l2nm_router_mac[0]=2; entry.l2nm_router_mac[5]=3;
    alignas(nlmsghdr) unsigned char bytes[NLMSG_SPACE(sizeof(body)+sizeof(entry))]{};
    auto *header=reinterpret_cast<nlmsghdr *>(bytes);
    header->nlmsg_type=RTM_FPM_ADD_L2_NEXTHOP_GROUP;
    header->nlmsg_len=NLMSG_LENGTH(sizeof(body)+(nh ? sizeof(entry) : 0));
    memcpy(NLMSG_DATA(header),&body,sizeof(body));
    if (nh) memcpy(bytes+NLMSG_HDRLEN+sizeof(body),&entry,sizeof(entry));
    sync.onMsgRaw(header); pipeline.flush();
}
std::map<std::string,std::string> read(Table &table, const std::string &key)
{
    std::vector<FieldValueTuple> fields;
    if (!table.get(key, fields))
    {
        std::cerr << "Missing native Redis object " << key << "\n"; assert(false);
    }
    return {fields.begin(), fields.end()};
}
int main(int argc, char **argv)
{
    assert(argc == 2); SonicDBConfig::initialize(argv[1]);
    Logger::setMinPrio(Logger::SWSS_INFO);
    Logger::swssOutputNotify("fpm-hld-redis", "STDERR");
    DBConnector db{"APPL_DB", 0}; RedisPipeline pipeline{&db};
    Table objects{&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME}, ids{&db, FPM_PROTECTION_ID_TABLE};
    Table pending{&db, "_" + std::string(APP_L2_NEXTHOP_GROUP_TABLE_NAME)};
    ConsumerStateTable consumer{&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME};
    auto drain = [&] {
        std::deque<KeyOpFieldsValuesTuple> rows;
        do { rows.clear(); consumer.pops(rows); } while (!rows.empty());
    };
    objects.set("200", {{"remote_vtep", "10.0.0.1"}});
    objects.set("201", {{"nexthop_group", "200"}});
    const auto kernelMember = read(objects, "200"), kernelGroup = read(objects, "201");
    auto sync = std::make_unique<RouteSync>(&pipeline);
    auto finish = [&] {
        nlmsghdr marker{}; marker.nlmsg_type=RTM_FPM_EVPN_MH_REPLAY_DONE;
        marker.nlmsg_len=NLMSG_LENGTH(0); sync->onMsgRaw(&marker); pipeline.flush();
    };
    sync->beginFpmProtectionReplay();
    member(*sync, pipeline, 0x40001001u); group(*sync, pipeline, 0x80001001u, 0x40001001u);
    std::vector<FieldValueTuple> fields;
    assert(!pending.get("1073741825", fields)); // No Redis SET before marker.
    finish();
    assert(read(pending, "1073741825").at("family") == "AF_INET");
    drain();
    const auto peer=read(objects, "1073741825"), peers=read(objects, "2147483649");
    assert((peer == std::map<std::string,std::string>{
        {"type", "l3"}, {"family", "AF_INET"}, {"remote_vtep", "10.0.0.3"}, {"router_mac", "02:00:00:00:00:03"}}));
    assert(peers.at("nexthop_group") == "1073741825");
    assert(peers.at("esi") == "00:00:00:00:00:00:00:00:00:00");
    assert(hasFpmProtectionId(ids, "1073741825") && hasFpmProtectionId(ids, "2147483649"));
    // Actual process restart reconstructs identity from public rows, not index.
    ids.del("1073741825"); ids.del("2147483649");
    sync.reset(); sync = std::make_unique<RouteSync>(&pipeline); sync->beginFpmProtectionReplay();
    member(*sync, pipeline, 0x4000ffffu); group(*sync, pipeline, 0x8000ffffu, 0x4000ffffu);
    assert(read(objects,"1073741825")==peer && read(objects,"2147483649")==peers);
    assert(!pending.get("1073741825",fields));
    finish(); drain();
    assert(read(objects,"1073741825")==peer && read(objects,"2147483649")==peers);
    // Incomplete snapshot is discarded, even after parsing valid new objects.
    sync->beginFpmProtectionReplay(); member(*sync,pipeline,0x40001234u);
    sync->onFpmDisconnected(); drain();
    assert(read(objects,"2147483649")==peers);
    // Preserve unrelated committed and queued kernel rows through empty replay.
    ProducerStateTable kernelPending{&pipeline, APP_L2_NEXTHOP_GROUP_TABLE_NAME, true};
    kernelPending.set("300", {{"remote_vtep", "10.0.0.8"}});
    kernelPending.set("301", {{"nexthop_group", "300"}}); pipeline.flush();
    sync->beginFpmProtectionReplay();
    assert(read(objects,"2147483649")==peers);
    finish();
    assert(!objects.get("1073741825",fields) && !pending.get("1073741825",fields));
    assert(!objects.get("2147483649",fields) && !pending.get("2147483649",fields));
    drain(); // Queued SET cannot resurrect retired objects after POP.
    assert(!objects.get("1073741825",fields) && !objects.get("2147483649",fields));
    assert(read(objects,"200")==kernelMember && read(objects,"201")==kernelGroup);
    assert(read(objects,"300").at("remote_vtep")=="10.0.0.8");
    assert(read(objects,"301").at("nexthop_group")=="300");
    sync.reset(); sync = std::make_unique<RouteSync>(&pipeline);
    member(*sync,pipeline,0x40001001u); group(*sync,pipeline,0x80001001u,0x40001001u); drain();
    assert(read(objects,"2147483650").at("nexthop_group")=="1073741826");
    std::cout << "Native Redis staged replay / stable identity / kernel ownership PASS\n";
}
