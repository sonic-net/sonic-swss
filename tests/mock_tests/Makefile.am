FLEX_CTR_DIR = $(top_srcdir)/orchagent/flex_counter
DEBUG_CTR_DIR = $(top_srcdir)/orchagent/debug_counter
P4_ORCH_DIR = $(top_srcdir)/orchagent/p4orch
DASH_ORCH_DIR = $(top_srcdir)/orchagent/dash
DASH_PROTO_DIR = $(top_srcdir)/orchagent/dash/proto

CFLAGS = -g -O0
CXXFLAGS = -g -O0

CFLAGS_SAI = -I /usr/include/sai

TESTS = tests tests_intfmgrd tests_teammgrd tests_portsyncd tests_fpmsyncd tests_fdbsyncd tests_neighsyncd tests_response_publisher tests_nbrmgrd tests_teamsyncd tests_macsecmgrd tests_vlanmgrd tests_vrfmgrd

noinst_PROGRAMS = tests tests_intfmgrd tests_teammgrd tests_portsyncd tests_fpmsyncd tests_fdbsyncd tests_neighsyncd tests_response_publisher tests_nbrmgrd tests_teamsyncd tests_macsecmgrd tests_vlanmgrd tests_vrfmgrd

LDADD_SAI = -lsaivs -lsairedis -lsaimeta -lsaimetadata

if DEBUG
DBGFLAGS = -ggdb -DDEBUG
else
DBGFLAGS = -g -DNDEBUG
endif

CFLAGS_GTEST =
LDADD_GTEST = -L/usr/src/gtest

## Orchagent Unit Tests

tests_INCLUDES = -I $(FLEX_CTR_DIR) -I $(DEBUG_CTR_DIR) -I $(top_srcdir)/lib -I$(top_srcdir)/cfgmgr -I$(top_srcdir)/orchagent -I$(P4_ORCH_DIR)/tests -I$(DASH_ORCH_DIR) -I$(top_srcdir)/warmrestart

tests_SOURCES = aclorch_ut.cpp \
                pfcwdorch_ut.cpp \
                aclorch_rule_ut.cpp \
                portsorch_ut.cpp \
                routeorch_ut.cpp \
                nhgorch_replace_ut.cpp \
                qosorch_ut.cpp \
                bufferhelper_ut.cpp \
                bufferorch_ut.cpp \
                buffermgrdyn_ut.cpp \
                fdborch/flush_syncd_notif_ut.cpp \
                macmoveguard/macmoveguard_ut.cpp \
                fdborch/fdborch_vxlan_ut.cpp \
                vrforch_ut.cpp \
                copp_ut.cpp \
                copporch_ut.cpp \
                saispy_ut.cpp \
                consumer_ut.cpp \
                sfloworh_ut.cpp \
                tunneldecaporch_ut.cpp \
                ut_saihelper.cpp \
                mock_orchagent_main.cpp \
                mock_dbconnector.cpp \
                mock_consumerstatetable.cpp \
                mock_subscriberstatetable.cpp \
                common/mock_shell_command.cpp \
                mock_table.cpp \
                mock_hiredis.cpp \
                mock_redisreply.cpp \
                mock_sai_api.cpp \
                bulker_ut.cpp \
                bulker_failure_ut.cpp \
                portmgr_ut.cpp \
                stpmgrd/stpmgr_ut.cpp \
                sflowmgrd_ut.cpp \
                policerorch_ut.cpp \
                vnetorch_ut.cpp \
                pfcactionhandler_ut.cpp \
                fake_response_publisher.cpp \
                swssnet_ut.cpp \
                flowcounterrouteorch_ut.cpp \
                orchdaemon_ut.cpp \
                intfsorch_ut.cpp \
                chassisorch_ut.cpp \
                evpnmhorch_ut.cpp \
                vxlanorch_ut.cpp \
                mux_rollback_ut.cpp \
                protnhg_ut.cpp \
                mux_subnet_slicing_ut.cpp \
                warmrestartassist_ut.cpp \
                test_failure_handling.cpp \
                switchorch_ut.cpp \
                warmrestarthelper_ut.cpp \
                neighorch_ut.cpp \
                dashenifwdorch_ut.cpp \
                dashorch_ut.cpp \
                dashvnetorch_ut.cpp \
                dashhaorch_ut.cpp \
                dashhafloworch_ut.cpp \
                dashrouteorch_ut.cpp \
                dashtunnelorch_ut.cpp \
                dashportmaporch_ut.cpp \
                dashmeterorch_ut.cpp \
                twamporch_ut.cpp \
                stporch_ut.cpp \
                srv6orch_ut.cpp \
                flexcounter_ut.cpp \
                pfcwdhw_counters_ut.cpp \
                pfcwd_counters_ut.cpp \
                pfcwd_history_ut.cpp \
                portphyattr_ut.cpp \
		portphyserdesattr_ut.cpp \
                counternameupdater_ut.cpp \
                hftelgroup_ut.cpp \
                hftelprofile_ut.cpp \
                mock_orch_test.cpp \
                mock_dash_orch_test.cpp \
                zmq_orch_ut.cpp \
                zmq_route_orch_ut.cpp \
                retrycache_ut.cpp \
                saihelper_ut.cpp \
                mock_saihelper.cpp \
                mirrororch_ut.cpp \
                macsecorch_ut.cpp \
                mirrororch_sample_port_sai_wrap.cpp \
                hftelorch_ut.cpp \
                hftelorch_notify_ut.cpp \
                coppstats_sai_wrap.cpp \
                shlorch_ut.cpp \
                mock_sai_fdb.cpp \
                mock_sai_tunnel.cpp \
                icmporch_ut.cpp \
                mock_sai_capability_wrap.cpp \
                notifications_ut.cpp \
                asan_ut.cpp \
                $(top_srcdir)/lib/asan.cpp \
                $(top_srcdir)/warmrestart/warmRestartHelper.cpp \
                $(top_srcdir)/lib/gearboxutils.cpp \
                $(top_srcdir)/lib/subintf.cpp \
                $(top_srcdir)/lib/recorder.cpp \
                $(top_srcdir)/lib/orch_zmq_config.cpp \
                $(top_srcdir)/orchagent/orchdaemon.cpp \
                $(top_srcdir)/orchagent/orch.cpp \
                $(top_srcdir)/orchagent/notifications.cpp \
                $(top_srcdir)/orchagent/routeorch.cpp \
                $(top_srcdir)/orchagent/mplsrouteorch.cpp \
                $(top_srcdir)/orchagent/fgnhgorch.cpp \
                $(top_srcdir)/orchagent/nhgbase.cpp \
                $(top_srcdir)/orchagent/nhgorch.cpp \
                $(top_srcdir)/orchagent/protnhg.cpp \
                $(top_srcdir)/orchagent/l2nhgorch.cpp \
                $(top_srcdir)/orchagent/cbf/cbfnhgorch.cpp \
                $(top_srcdir)/orchagent/cbf/nhgmaporch.cpp \
                $(top_srcdir)/orchagent/neighorch.cpp \
                $(top_srcdir)/orchagent/intfsorch.cpp \
                $(top_srcdir)/orchagent/port/port_capabilities.cpp \
                $(top_srcdir)/orchagent/port/porthlpr.cpp \
                $(top_srcdir)/orchagent/portsorch.cpp \
                $(top_srcdir)/orchagent/evpnmhorch.cpp \
                $(top_srcdir)/orchagent/fabricportsorch.cpp \
                $(top_srcdir)/orchagent/copporch.cpp \
                $(top_srcdir)/orchagent/tunneldecaporch.cpp \
                $(top_srcdir)/orchagent/qosorch.cpp \
                $(top_srcdir)/orchagent/buffer/bufferhelper.cpp \
                $(top_srcdir)/orchagent/bufferorch.cpp \
                $(top_srcdir)/orchagent/mirror/mirror_capabilities.cpp \
                $(top_srcdir)/orchagent/mirrororch.cpp \
                $(top_srcdir)/orchagent/fdborch.cpp \
                $(top_srcdir)/orchagent/macmoveguard.cpp \
                $(top_srcdir)/orchagent/aclorch.cpp \
                $(top_srcdir)/orchagent/pbh/pbhcap.cpp \
                $(top_srcdir)/orchagent/pbh/pbhcnt.cpp \
                $(top_srcdir)/orchagent/pbh/pbhmgr.cpp \
                $(top_srcdir)/orchagent/pbh/pbhrule.cpp \
                $(top_srcdir)/orchagent/pbhorch.cpp \
                $(top_srcdir)/orchagent/saihelper.cpp \
                $(top_srcdir)/orchagent/saiattr.cpp \
                $(top_srcdir)/orchagent/switch/switch_capabilities.cpp \
                $(top_srcdir)/orchagent/switch/switch_helper.cpp \
                $(top_srcdir)/orchagent/switch/trimming/capabilities.cpp \
                $(top_srcdir)/orchagent/switch/trimming/helper.cpp \
                $(top_srcdir)/orchagent/switchorch.cpp \
                $(top_srcdir)/orchagent/pfcwdorch.cpp \
                $(top_srcdir)/orchagent/pfcwdsworch.cpp \
                $(top_srcdir)/orchagent/pfcwdhworch.cpp \
                $(top_srcdir)/orchagent/pfcactionhandler.cpp \
                $(top_srcdir)/orchagent/policerorch.cpp \
                $(top_srcdir)/orchagent/crmorch.cpp \
                $(top_srcdir)/orchagent/request_parser.cpp \
                $(top_srcdir)/orchagent/vrforch.cpp \
                $(top_srcdir)/orchagent/countercheckorch.cpp \
                $(top_srcdir)/orchagent/vxlanorch.cpp \
                $(top_srcdir)/orchagent/tunneltermhelper.cpp \
                $(top_srcdir)/orchagent/vnetorch.cpp \
                $(top_srcdir)/orchagent/dtelorch.cpp \
                $(top_srcdir)/orchagent/flexcounterorch.cpp \
                $(top_srcdir)/orchagent/watermarkorch.cpp \
                $(top_srcdir)/orchagent/notificationconsumerstatsorch.cpp \
                $(top_srcdir)/orchagent/chassisorch.cpp \
                $(top_srcdir)/orchagent/sfloworch.cpp \
                $(top_srcdir)/orchagent/debugcounterorch.cpp \
                $(top_srcdir)/orchagent/natorch.cpp \
                $(top_srcdir)/orchagent/muxorch.cpp \
                $(top_srcdir)/orchagent/mlagorch.cpp \
                $(top_srcdir)/orchagent/isolationgrouporch.cpp \
                $(top_srcdir)/orchagent/macsecorch.cpp \
                $(top_srcdir)/orchagent/macsecpost.cpp \
                $(top_srcdir)/orchagent/lagid.cpp \
                $(top_srcdir)/orchagent/bfdorch.cpp \
                $(top_srcdir)/orchagent/icmporch.cpp \
                $(top_srcdir)/orchagent/srv6orch.cpp \
                $(top_srcdir)/orchagent/nvgreorch.cpp \
                $(top_srcdir)/cfgmgr/portmgr.cpp \
                $(top_srcdir)/cfgmgr/stpmgr.cpp \
                $(top_srcdir)/cfgmgr/sflowmgr.cpp \
                $(top_srcdir)/orchagent/zmqorch.cpp \
                $(top_srcdir)/orchagent/zmqrouteorch.cpp \
                $(top_srcdir)/orchagent/namelabelmapper.cpp \
                $(top_srcdir)/orchagent/dash/dashenifwdorch.cpp \
                $(top_srcdir)/orchagent/dash/dashenifwdinfo.cpp \
                $(top_srcdir)/orchagent/dash/dashaclorch.cpp \
                $(top_srcdir)/orchagent/dash/dashorch.cpp \
                $(top_srcdir)/orchagent/dash/dashaclgroupmgr.cpp \
                $(top_srcdir)/orchagent/dash/dashtagmgr.cpp \
                $(top_srcdir)/orchagent/dash/dashrouteorch.cpp \
                $(top_srcdir)/orchagent/dash/dashtunnelorch.cpp \
                $(top_srcdir)/orchagent/dash/dashvnetorch.cpp \
                $(top_srcdir)/orchagent/dash/dashhaorch.cpp \
                $(top_srcdir)/orchagent/dash/dashhafloworch.cpp \
                $(top_srcdir)/orchagent/dash/dashmeterorch.cpp \
                $(top_srcdir)/orchagent/dash/dashportmaporch.cpp \
                $(top_srcdir)/orchagent/dash/dashresulthelper.cpp \
                $(top_srcdir)/orchagent/dash/dashcounter.cpp \
                $(top_srcdir)/cfgmgr/buffermgrdyn.cpp \
                $(top_srcdir)/warmrestart/warmRestartAssist.cpp \
                $(top_srcdir)/orchagent/dash/pbutils.cpp \
                $(top_srcdir)/cfgmgr/coppmgr.cpp \
                $(top_srcdir)/orchagent/twamporch.cpp \
                $(top_srcdir)/orchagent/stporch.cpp \
                $(top_srcdir)/orchagent/nexthopkey.cpp \
                $(top_srcdir)/orchagent/high_frequency_telemetry/hftelorch.cpp \
                $(top_srcdir)/orchagent/high_frequency_telemetry/hftelprofile.cpp \
                $(top_srcdir)/orchagent/high_frequency_telemetry/counternameupdater.cpp \
                $(top_srcdir)/orchagent/high_frequency_telemetry/hftelutils.cpp \
                $(top_srcdir)/orchagent/high_frequency_telemetry/hftelgroup.cpp \
                $(top_srcdir)/orchagent/shlorch.cpp



tests_SOURCES += common/vxlan_ut_helpers.cpp
tests_SOURCES += common/mock_test_helpers.cpp
tests_SOURCES += $(FLEX_CTR_DIR)/flex_counter_manager.cpp $(FLEX_CTR_DIR)/flex_counter_stat_manager.cpp $(FLEX_CTR_DIR)/flow_counter_handler.cpp $(FLEX_CTR_DIR)/flowcounterrouteorch.cpp
tests_SOURCES += $(DEBUG_CTR_DIR)/debug_counter.cpp $(DEBUG_CTR_DIR)/drop_counter.cpp
tests_SOURCES += $(P4_ORCH_DIR)/p4orch.cpp \
		 $(P4_ORCH_DIR)/p4orch_util.cpp \
		 $(P4_ORCH_DIR)/p4oidmapper.cpp \
		 $(P4_ORCH_DIR)/tables_definition_manager.cpp \
		 $(P4_ORCH_DIR)/router_interface_manager.cpp \
		 $(P4_ORCH_DIR)/neighbor_manager.cpp \
		 $(P4_ORCH_DIR)/next_hop_manager.cpp \
		 $(P4_ORCH_DIR)/route_manager.cpp \
		 $(P4_ORCH_DIR)/acl_util.cpp \
		 $(P4_ORCH_DIR)/acl_table_manager.cpp \
		 $(P4_ORCH_DIR)/acl_rule_manager.cpp \
		 $(P4_ORCH_DIR)/wcmp_manager.cpp \
		 $(P4_ORCH_DIR)/mirror_session_manager.cpp \
		 $(P4_ORCH_DIR)/gre_tunnel_manager.cpp \
		 $(P4_ORCH_DIR)/l3_admit_manager.cpp \
		 $(P4_ORCH_DIR)/l3_multicast_manager.cpp \
                 $(P4_ORCH_DIR)/tunnel_decap_group_manager.cpp\
		 $(P4_ORCH_DIR)/ip_multicast_manager.cpp \
		 $(P4_ORCH_DIR)/ext_tables_manager.cpp \
		 $(P4_ORCH_DIR)/tests/mock_sai_switch.cpp

tests_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
# The stpmgrd tests bind the stpd and stpmgrd IPC sockets in a writable
# temp dir; /var/run is not bindable in the build container.
tests_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_INCLUDES) \
                 -DSTPD_SOCK_NAME='"/tmp/stpmgr_ut/stpipc.sock"' \
                 -DSTPMGRD_SOCK_NAME='"/tmp/stpmgr_ut/stpmgrd.sock"'
tests_LDFLAGS = -Wl,--wrap=sai_query_stats_st_capability -Wl,--wrap=sai_query_attribute_capability \
                -Wl,--wrap=sai_query_attribute_enum_values_capability -Wl,--wrap=sai_metadata_get_attr_metadata \
                -Wl,--wrap=sai_query_stats_capability -Wl,--wrap=sai_object_type_get_availability
tests_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -lnl-genl-3 -lhiredis -lhiredis -lpthread \
        -lswsscommon -lswsscommon -lgtest -lgtest_main -lzmq -lnl-3 -lnl-route-3 -lgmock -lgmock_main -lprotobuf -ldashapi

## portsyncd unit tests

tests_portsyncd_SOURCES = portsyncd/portsyncd_ut.cpp \
                          $(top_srcdir)/lib/recorder.cpp \
                          $(top_srcdir)/portsyncd/linksync.cpp \
                          mock_dbconnector.cpp \
                          common/mock_shell_command.cpp \
                          mock_table.cpp \
                          mock_hiredis.cpp \
                          mock_redisreply.cpp

tests_portsyncd_INCLUDES = -I $(top_srcdir)/portsyncd -I $(top_srcdir)/cfgmgr -I $(top_srcdir)/lib
tests_portsyncd_CXXFLAGS = -Wl,-wrap,if_nameindex -Wl,-wrap,if_freenameindex
tests_portsyncd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST)
tests_portsyncd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(tests_portsyncd_INCLUDES)
tests_portsyncd_LDADD = $(LDADD_GTEST) -lnl-genl-3 -lhiredis -lhiredis \
        -lswsscommon -lswsscommon -lgtest -lgtest_main -lnl-3 -lnl-route-3 -lpthread

## intfmgrd unit tests

tests_intfmgrd_SOURCES = intfmgrd/intfmgr_ut.cpp \
                         $(top_srcdir)/cfgmgr/intfmgr.cpp \
                         $(top_srcdir)/lib/subintf.cpp \
                         $(top_srcdir)/lib/recorder.cpp \
                         $(top_srcdir)/orchagent/orch.cpp \
                         $(top_srcdir)/orchagent/request_parser.cpp \
                         mock_orchagent_main.cpp \
                         mock_dbconnector.cpp \
                         mock_table.cpp \
                         mock_hiredis.cpp \
                         fake_response_publisher.cpp \
                         mock_redisreply.cpp \
                         common/mock_shell_command.cpp

tests_intfmgrd_INCLUDES = $(tests_INCLUDES) -I$(top_srcdir)/cfgmgr -I$(top_srcdir)/lib
tests_intfmgrd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_intfmgrd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_intfmgrd_INCLUDES)
tests_intfmgrd_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -lnl-genl-3 -lhiredis -lhiredis \
        -lswsscommon -lswsscommon -lgtest -lgtest_main -lzmq -lnl-3 -lnl-route-3 -lpthread -lgmock -lgmock_main

## vlanmgrd unit tests

tests_vlanmgrd_SOURCES = vlanmgrd/vlanmgr_switch_ut.cpp \
                         $(top_srcdir)/cfgmgr/vlanmgr.cpp \
                         $(top_srcdir)/lib/recorder.cpp \
                         $(top_srcdir)/orchagent/orch.cpp \
                         $(top_srcdir)/orchagent/request_parser.cpp \
                         mock_dbconnector.cpp \
                         mock_table.cpp \
                         mock_hiredis.cpp \
                         fake_response_publisher.cpp \
                         mock_redisreply.cpp \
                         common/mock_shell_command.cpp

tests_vlanmgrd_INCLUDES = -I$(top_srcdir)/cfgmgr -I$(top_srcdir)/lib -I$(top_srcdir)/orchagent -I $(FLEX_CTR_DIR) -I $(DEBUG_CTR_DIR) -I$(P4_ORCH_DIR)/tests
tests_vlanmgrd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_vlanmgrd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_vlanmgrd_INCLUDES)
tests_vlanmgrd_LDADD = $(LDADD_GTEST) -lnl-genl-3 -lhiredis -lhiredis \
        -lswsscommon -lswsscommon -lgtest -lgtest_main -lzmq -lnl-3 -lnl-route-3 -lpthread -lgmock -lgmock_main

## teammgrd unit tests

tests_teammgrd_SOURCES = teammgrd/teammgr_ut.cpp \
                         $(top_srcdir)/cfgmgr/teammgr.cpp \
                         $(top_srcdir)/lib/subintf.cpp \
                         $(top_srcdir)/lib/recorder.cpp \
                         $(top_srcdir)/orchagent/orch.cpp \
                         $(top_srcdir)/orchagent/request_parser.cpp \
                         mock_orchagent_main.cpp \
                         mock_dbconnector.cpp \
                         mock_table.cpp \
                         mock_hiredis.cpp \
                         fake_response_publisher.cpp \
                         mock_redisreply.cpp \
                         common/mock_shell_command.cpp

tests_teammgrd_INCLUDES = $(tests_INCLUDES) -I$(top_srcdir)/cfgmgr -I$(top_srcdir)/lib
tests_teammgrd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_teammgrd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_teammgrd_INCLUDES)
tests_teammgrd_CXXFLAGS = -Wl,-wrap,nl_socket_alloc -Wl,-wrap,nl_socket_free -Wl,-wrap,nl_connect \
        -Wl,-wrap,nl_close -Wl,-wrap,if_nametoindex -Wl,-wrap,rtnl_link_alloc \
        -Wl,-wrap,rtnl_link_put -Wl,-wrap,nl_addr_build -Wl,-wrap,nl_addr_put \
        -Wl,-wrap,rtnl_link_set_addr -Wl,-wrap,rtnl_link_get_kernel -Wl,-wrap,rtnl_link_change
tests_teammgrd_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -ldl -lhiredis \
        -lswsscommon -lgtest -lyaml-cpp -lgtest_main -lzmq -lpthread -lgmock -lgmock_main

## macsecmgrd unit tests

tests_macsecmgrd_SOURCES = macsecmgrd/macsecmgr_ut.cpp \
                           $(top_srcdir)/cfgmgr/macsecmgr.cpp \
                           $(top_srcdir)/lib/recorder.cpp \
                           $(top_srcdir)/orchagent/orch.cpp \
                           $(top_srcdir)/orchagent/request_parser.cpp \
                           mock_orchagent_main.cpp \
                           mock_dbconnector.cpp \
                           mock_table.cpp \
                           mock_hiredis.cpp \
                           fake_response_publisher.cpp \
                           mock_redisreply.cpp \
                           common/mock_shell_command.cpp

tests_macsecmgrd_INCLUDES = $(tests_INCLUDES) -I$(top_srcdir)/cfgmgr -I$(top_srcdir)/lib
tests_macsecmgrd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_macsecmgrd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_macsecmgrd_INCLUDES)
tests_macsecmgrd_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -ldl -lhiredis \
        -lswsscommon -lgtest -lgtest_main -lzmq -lpthread -lgmock -lgmock_main

## fpmsyncd unit tests

tests_fpmsyncd_SOURCES = fpmsyncd/test_fpmlink.cpp \
                         fpmsyncd/test_routesync.cpp \
                         fpmsyncd/routesendcoalescer_ut.cpp \
                         fpmsyncd/receive_srv6_steer_routes_ut.cpp \
                         fpmsyncd/receive_srv6_mysids_ut.cpp \
                         fpmsyncd/ut_helpers_fpmsyncd.cpp \
                         fpmsyncd/fpmsyncd_evpn_mh_ut.cpp \
                         fpmsyncd/macsync_ut.cpp \
                         fdbsyncd/fake_subscriberstatetable.cpp \
                         fake_netlink.cpp \
                         fake_warmstarthelper.cpp \
                         fake_producerstatetable.cpp \
                         mock_dbconnector.cpp \
                         mock_table.cpp \
                         mock_hiredis.cpp \
                         $(top_srcdir)/lib/orch_zmq_config.cpp \
                         $(top_srcdir)/warmrestart/ \
                         $(top_srcdir)/fpmsyncd/fpmlink.cpp \
                         $(top_srcdir)/fpmsyncd/routesync.cpp \
                         $(top_srcdir)/fpmsyncd/routesendcoalescer.cpp \
                         $(top_srcdir)/fpmsyncd/macsync.cpp

tests_fpmsyncd_INCLUDES = $(tests_INCLUDES) -I$(top_srcdir)/tests_fpmsyncd -I$(top_srcdir)/lib -I$(top_srcdir)/warmrestart -I$(top_srcdir)/fpmsyncd
tests_fpmsyncd_CXXFLAGS = -Wl,-wrap,rtnl_link_i2name
tests_fpmsyncd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_fpmsyncd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_fpmsyncd_INCLUDES)
tests_fpmsyncd_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -lnl-genl-3 -lhiredis -lhiredis \
        -lswsscommon -lswsscommon -lyaml-cpp -lgtest -lgtest_main -lzmq -lnl-3 -lnl-route-3 -lpthread -lgmock -lgmock_main

## fdbsyncd unit tests

tests_fdbsyncd_SOURCES = fdbsyncd/fdbsyncd_ut.cpp \
                         fdbsyncd/fake_warmstarthelper.cpp \
                         fdbsyncd/fake_warmstartassist.cpp \
                         fdbsyncd/fake_producerstatetable.cpp \
                         fdbsyncd/fake_subscriberstatetable.cpp \
                         mock_dbconnector.cpp \
                         mock_table.cpp \
                         mock_hiredis.cpp \
                         mock_redisreply.cpp \
                         common/mock_shell_command.cpp \
                         $(top_srcdir)/fdbsyncd/fdbsync.cpp

tests_fdbsyncd_INCLUDES = $(tests_INCLUDES) -I$(top_srcdir)/tests_fdbsyncd -I$(top_srcdir)/lib -I$(top_srcdir)/warmrestart
tests_fdbsyncd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_fdbsyncd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_fdbsyncd_INCLUDES)
tests_fdbsyncd_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -lnl-genl-3 -lhiredis -lhiredis \
        -lswsscommon -lswsscommon -lgtest -lgtest_main -lzmq -lnl-3 -lnl-route-3 -lpthread -lgmock -lgmock_main

## neighsyncd unit tests

tests_neighsyncd_SOURCES = neighsyncd/neighsync_ut.cpp \
                           fdbsyncd/fake_warmstartassist.cpp \
                           fdbsyncd/fake_producerstatetable.cpp \
                           fdbsyncd/fake_subscriberstatetable.cpp \
                           mock_dbconnector.cpp \
                           mock_table.cpp \
                           mock_hiredis.cpp \
                           mock_redisreply.cpp \
                           $(top_srcdir)/neighsyncd/neighsync.cpp

tests_neighsyncd_INCLUDES = $(tests_INCLUDES) -I$(top_srcdir)/neighsyncd
tests_neighsyncd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST)
tests_neighsyncd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(tests_neighsyncd_INCLUDES)
tests_neighsyncd_LDADD = $(LDADD_GTEST) -lnl-genl-3 -lhiredis \
        -lswsscommon -lgtest -lgtest_main -lzmq -lnl-3 -lnl-route-3 -lpthread -lgmock -lgmock_main

## response publisher unit tests

tests_response_publisher_SOURCES = response_publisher/response_publisher_ut.cpp \
                                   $(top_srcdir)/orchagent/response_publisher.cpp \
                                   $(top_srcdir)/lib/recorder.cpp \
                                   mock_orchagent_main.cpp \
                                   mock_dbconnector.cpp \
                                   mock_table.cpp \
                                   mock_hiredis.cpp \
                                   mock_redisreply.cpp

tests_response_publisher_INCLUDES = $(tests_INCLUDES)
tests_response_publisher_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_response_publisher_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_response_publisher_INCLUDES)
tests_response_publisher_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -lnl-genl-3 -lhiredis -lhiredis \
        -lswsscommon -lswsscommon -lyaml-cpp -lgtest -lgtest_main -lzmq -lnl-3 -lnl-route-3 -lpthread

## nbrmgrd unit tests

tests_nbrmgrd_SOURCES = nbrmgrd/nbrmgr_ut.cpp \
                         $(top_srcdir)/cfgmgr/nbrmgr.cpp \
                         $(top_srcdir)/lib/subintf.cpp \
                         $(top_srcdir)/lib/recorder.cpp \
                         $(top_srcdir)/orchagent/orch.cpp \
                         $(top_srcdir)/orchagent/request_parser.cpp \
                         mock_orchagent_main.cpp \
                         mock_dbconnector.cpp \
                         mock_table.cpp \
                         mock_consumerstatetable.cpp \
                         mock_hiredis.cpp \
                         fake_response_publisher.cpp \
                         mock_redisreply.cpp \
                         common/mock_shell_command.cpp

tests_nbrmgrd_INCLUDES = $(tests_INCLUDES) -I$(top_srcdir)/cfgmgr -I$(top_srcdir)/lib
tests_nbrmgrd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_nbrmgrd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_nbrmgrd_INCLUDES)
tests_nbrmgrd_CXXFLAGS = -Wl,-wrap,nl_socket_alloc -Wl,-wrap,nl_connect -Wl,-wrap,nl_send_auto \
        -Wl,-wrap,if_nametoindex -Wl,-wrap,nlmsg_alloc
tests_nbrmgrd_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -lnl-genl-3 -lhiredis -lhiredis \
        -lswsscommon -lswsscommon -lgtest -lgtest_main -lzmq -lnl-3 -lnl-route-3 -lpthread -lgmock -lgmock_main

## vrfmgrd unit tests

tests_vrfmgrd_SOURCES = vrfmgrd/vrfmgr_ut.cpp \
                         $(top_srcdir)/cfgmgr/vrfmgr.cpp \
                         $(top_srcdir)/lib/recorder.cpp \
                         $(top_srcdir)/orchagent/orch.cpp \
                         $(top_srcdir)/orchagent/request_parser.cpp \
                         mock_orchagent_main.cpp \
                         mock_dbconnector.cpp \
                         mock_table.cpp \
                         mock_consumerstatetable.cpp \
                         mock_subscriberstatetable.cpp \
                         fake_producerstatetable.cpp \
                         mock_hiredis.cpp \
                         fake_response_publisher.cpp \
                         mock_redisreply.cpp \
                         common/mock_shell_command.cpp

tests_vrfmgrd_INCLUDES = $(tests_INCLUDES) -I$(top_srcdir)/cfgmgr -I$(top_srcdir)/lib
tests_vrfmgrd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_vrfmgrd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_vrfmgrd_INCLUDES)
tests_vrfmgrd_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -lnl-genl-3 -lhiredis -lhiredis \
        -lswsscommon -lgtest -lgtest_main -lzmq -lnl-3 -lnl-route-3 -lpthread -lgmock -lgmock_main


tests_teamsyncd_SOURCES = teamsync_ut.cpp \
                          teamsyncd/teamsyncd_ut.cpp \
                          teamsyncd/mock_libteam.cpp \
                          $(top_srcdir)/lib/recorder.cpp \
                          $(top_srcdir)/teamsyncd/teamsync.cpp \
                          mock_dbconnector.cpp \
                          common/mock_shell_command.cpp \
                          mock_table.cpp \
                          mock_hiredis.cpp \
                          mock_redisreply.cpp

tests_teamsyncd_INCLUDES = $(tests_INCLUDES) -I$(top_srcdir)/teamsyncd -I$(top_srcdir)/cfgmgr -I$(top_srcdir)/lib
tests_teamsyncd_CXXFLAGS = -Wl,-wrap,if_nameindex -Wl,-wrap,if_freenameindex
tests_teamsyncd_CFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI)
tests_teamsyncd_CPPFLAGS = $(DBGFLAGS) $(AM_CFLAGS) $(CFLAGS_COMMON) $(CFLAGS_GTEST) $(CFLAGS_SAI) $(tests_teamsyncd_INCLUDES)
tests_teamsyncd_LDADD = $(LDADD_GTEST) $(LDADD_SAI) -lnl-genl-3 \
        -lswsscommon -lyaml-cpp -ldl -lhiredis -lgtest -lgtest_main -lpthread -lteam -lteamdctl -lnl-route-3

LOG_DRIVER = $(top_srcdir)/run-gtest-suite.py
