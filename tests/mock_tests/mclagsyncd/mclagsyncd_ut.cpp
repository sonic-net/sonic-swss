#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mock_table.h"
#include "dbconnector.h"
#include "select.h"
#include "table.h"
#define private public
#include "mclagsyncd/mclaglink.h"
#undef private

using namespace swss;

namespace mclagsyncd_test
{
    /*
     * Build the payload of an MCLAG_MSG_TYPE_PORT_ISOLATE message, in the form
     * that iccpd sends (src/iccpd/src/mlacp_link_handler.c in sonic-buildimage):
     * an ISOLATE_SRC sub-option naming the peer link, then an ISOLATE_DST
     * sub-option listing each MC-LAG PortChannel followed by its member ports.
     */
    static std::vector<char> isolateMsg(const std::string &src, const std::string &dst)
    {
        std::vector<char> buf(2 * MCLAG_SUB_OPTION_HDR_LEN + src.size() + dst.size());
        char *cur = buf.data();

        auto hdr = reinterpret_cast<mclag_sub_option_hdr_t *>(cur);
        hdr->op_type = MCLAG_SUB_OPTION_TYPE_ISOLATE_SRC;
        hdr->op_len = static_cast<uint16_t>(src.size());
        memcpy(cur + MCLAG_SUB_OPTION_HDR_LEN, src.data(), src.size());
        cur += MCLAG_SUB_OPTION_HDR_LEN + src.size();

        hdr = reinterpret_cast<mclag_sub_option_hdr_t *>(cur);
        hdr->op_type = MCLAG_SUB_OPTION_TYPE_ISOLATE_DST;
        hdr->op_len = static_cast<uint16_t>(dst.size());
        memcpy(cur + MCLAG_SUB_OPTION_HDR_LEN, dst.data(), dst.size());

        return buf;
    }

    static std::string field(Table &table, const std::string &key, const std::string &name)
    {
        std::vector<FieldValueTuple> fvs;

        if (!table.get(key, fvs))
        {
            return "";
        }

        for (const auto &fv : fvs)
        {
            if (fvField(fv) == name)
            {
                return fvValue(fv);
            }
        }

        return "";
    }

    /*
     * On a platform outside the isolation group list, mclagsyncd isolates the
     * peer link with an ACL. The rule matches OUT_PORTS, which only the MCLAG
     * ACL table type supports, so the table must use the MCLAG type. With the L3
     * type, orchagent rejects the rule and the peer link is never isolated.
     */
    TEST(MclagLinkTest, PortIsolateAclUsesMclagTableType)
    {
        testing_db::reset();
        unsetenv("platform");

        Select select;
        MclagLink link(&select, 0);

        auto msg = isolateMsg("Ethernet60", "PortChannel0001,Ethernet0,PortChannel0002,Ethernet4");
        link.setPortIsolate(msg.data());

        DBConnector appl_db("APPL_DB", 0);
        Table acl_table(&appl_db, APP_ACL_TABLE_TABLE_NAME);
        Table acl_rule(&appl_db, APP_ACL_RULE_TABLE_NAME);

        EXPECT_EQ(field(acl_table, "mclag", "type"), "MCLAG");
        EXPECT_EQ(field(acl_table, "mclag", "ports"), "Ethernet60");

        /* An OUT_PORTS match sees the physical port that a frame leaves by, so
         * the rule lists the member ports, not the PortChannels. */
        EXPECT_EQ(field(acl_rule, "mclag:mclag", "OUT_PORTS"), "Ethernet0,Ethernet4");
        EXPECT_EQ(field(acl_rule, "mclag:mclag", "PACKET_ACTION"), "DROP");

        /* setPortIsolate() records the table as created in a function-static
         * flag, which outlives the mock database. An isolation message with no
         * destination ports deletes the table and clears the flag, so that a
         * repeated run (--gtest_repeat) creates the table again. */
        auto clear = isolateMsg("Ethernet60", "");
        link.setPortIsolate(clear.data());

        EXPECT_EQ(field(acl_table, "mclag", "type"), "");
    }

    /*
     * On a platform in the isolation group list, mclagsyncd isolates the peer
     * link with a bridge port isolation group, whose members are the MC-LAG
     * PortChannels, not their member ports.
     */
    TEST(MclagLinkTest, PortIsolateIsolationGroupUsesPortChannels)
    {
        testing_db::reset();
        setenv("platform", BRCM_PLATFORM_SUBSTRING, 1);

        Select select;
        MclagLink link(&select, 0);

        auto msg = isolateMsg("Ethernet60", "PortChannel0001,Ethernet0,PortChannel0002,Ethernet4");
        link.setPortIsolate(msg.data());

        DBConnector appl_db("APPL_DB", 0);
        Table iso_grp(&appl_db, APP_ISOLATION_GROUP_TABLE_NAME);

        EXPECT_EQ(field(iso_grp, "MCLAG_ISO_GRP", "TYPE"), "bridge-port");
        EXPECT_EQ(field(iso_grp, "MCLAG_ISO_GRP", "PORTS"), "Ethernet60");
        EXPECT_EQ(field(iso_grp, "MCLAG_ISO_GRP", "MEMBERS"), "PortChannel0001,PortChannel0002");

        unsetenv("platform");
    }
}
