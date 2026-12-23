import pytest
import time
import re
import json
import itertools

from swsscommon import swsscommon

from dvslib.dvs_common import wait_for_result, PollingConfig


@pytest.mark.usefixtures('dvs_lag_manager')
class TestPortchannel(object):
    def test_Portchannel(self, dvs, testlog):

        # create port channel
        db = swsscommon.DBConnector(0, dvs.redis_sock, 0)
        ps = swsscommon.ProducerStateTable(db, "LAG_TABLE")
        fvs = swsscommon.FieldValuePairs([("admin", "up"), ("mtu", "1500")])

        ps.set("PortChannel0001", fvs)

        # create port channel member
        ps = swsscommon.ProducerStateTable(db, "LAG_MEMBER_TABLE")
        fvs = swsscommon.FieldValuePairs([("status", "enabled")])

        ps.set("PortChannel0001:Ethernet0", fvs)

        time.sleep(1)

        # check asic db
        asicdb = swsscommon.DBConnector(1, dvs.redis_sock, 0)

        lagtbl = swsscommon.Table(asicdb, "ASIC_STATE:SAI_OBJECT_TYPE_LAG")
        lags = lagtbl.getKeys()
        assert len(lags) == 1

        lagmtbl = swsscommon.Table(asicdb, "ASIC_STATE:SAI_OBJECT_TYPE_LAG_MEMBER")
        lagms = lagmtbl.getKeys()
        assert len(lagms) == 1

        (status, fvs) = lagmtbl.get(lagms[0])
        fvs = dict(fvs)
        assert status
        assert "SAI_LAG_MEMBER_ATTR_LAG_ID" in fvs
        assert fvs.pop("SAI_LAG_MEMBER_ATTR_LAG_ID") == lags[0]
        assert "SAI_LAG_MEMBER_ATTR_PORT_ID" in fvs
        assert dvs.asicdb.portoidmap[fvs.pop("SAI_LAG_MEMBER_ATTR_PORT_ID")] == "Ethernet0"
        assert "SAI_LAG_MEMBER_ATTR_INGRESS_DISABLE" in fvs
        assert fvs.pop("SAI_LAG_MEMBER_ATTR_INGRESS_DISABLE") == "false"
        assert "SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE" in fvs
        assert fvs.pop("SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE") == "false"
        assert not fvs

        ps = swsscommon.ProducerStateTable(db, "LAG_MEMBER_TABLE")
        fvs = swsscommon.FieldValuePairs([("status", "disabled")])

        ps.set("PortChannel0001:Ethernet0", fvs)

        time.sleep(1)

        lagmtbl = swsscommon.Table(asicdb, "ASIC_STATE:SAI_OBJECT_TYPE_LAG_MEMBER")
        lagms = lagmtbl.getKeys()
        assert len(lagms) == 1

        (status, fvs) = lagmtbl.get(lagms[0])
        fvs = dict(fvs)
        assert status
        assert "SAI_LAG_MEMBER_ATTR_LAG_ID" in fvs
        assert fvs.pop("SAI_LAG_MEMBER_ATTR_LAG_ID") == lags[0]
        assert "SAI_LAG_MEMBER_ATTR_PORT_ID" in fvs
        assert dvs.asicdb.portoidmap[fvs.pop("SAI_LAG_MEMBER_ATTR_PORT_ID")] == "Ethernet0"
        assert "SAI_LAG_MEMBER_ATTR_INGRESS_DISABLE" in fvs
        assert fvs.pop("SAI_LAG_MEMBER_ATTR_INGRESS_DISABLE") == "true"
        assert "SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE" in fvs
        assert fvs.pop("SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE") == "true"
        assert not fvs

        # remove port channel member
        ps = swsscommon.ProducerStateTable(db, "LAG_MEMBER_TABLE")
        ps._del("PortChannel0001:Ethernet0")

        # remove port channel
        ps = swsscommon.ProducerStateTable(db, "LAG_TABLE")
        ps._del("PortChannel0001")

        time.sleep(1)

        # check asic db
        lags = lagtbl.getKeys()
        assert len(lags) == 0

        lagms = lagmtbl.getKeys()
        assert len(lagms) == 0

    @pytest.mark.parametrize("fast_rate", [False, True])
    def test_Portchannel_fast_rate(self, dvs, testlog, fast_rate):
        po_id = "0003"
        po_member = "Ethernet16"

        # Create PortChannel
        self.dvs_lag.create_port_channel(po_id, fast_rate=fast_rate)
        self.dvs_lag.get_and_verify_port_channel(1)

        # Add member to PortChannel
        self.dvs_lag.create_port_channel_member(po_id, po_member)
        self.dvs_lag.get_and_verify_port_channel_members(1)

        # test fast rate configuration
        self.dvs_lag.get_and_verify_port_channel_fast_rate(po_id, fast_rate)

        # remove PortChannel
        self.dvs_lag.create_port_channel_member(po_id, po_member)
        self.dvs_lag.remove_port_channel(po_id)
        self.dvs_lag.get_and_verify_port_channel(0)

    @pytest.mark.parametrize("active", [None, False, True])
    def test_Portchannel_lacp_mode(self, dvs, testlog, active):
        po_id = "0003"
        po_member = "Ethernet16"

        # Create PortChannel; no "active" field means LACP active mode
        self.dvs_lag.create_port_channel(po_id, active=active)
        self.dvs_lag.get_and_verify_port_channel(1)

        # Add member to PortChannel
        self.dvs_lag.create_port_channel_member(po_id, po_member)
        self.dvs_lag.get_and_verify_port_channel_members(1)

        # test LACP activity mode (active/passive) configuration
        self.dvs_lag.get_and_verify_port_channel_active(po_id, active is not False)

        # remove PortChannel
        self.dvs_lag.remove_port_channel_member(po_id, po_member)
        self.dvs_lag.remove_port_channel(po_id)
        self.dvs_lag.get_and_verify_port_channel(0)


    def test_Portchannel_fallback_timeout(self, dvs, testlog):
        po_id = "0003"
        po_member = "Ethernet16"
        fallback_timeout = 60

        # Create PortChannel with fallback enabled and a configurable fallback_timeout
        self.dvs_lag.create_port_channel(po_id, fallback=True, fallback_timeout=fallback_timeout)
        self.dvs_lag.get_and_verify_port_channel(1)

        # Add member to PortChannel
        self.dvs_lag.create_port_channel_member(po_id, po_member)
        self.dvs_lag.get_and_verify_port_channel_members(1)

        # verify fallback and fallback_timeout in teamd runner config
        self.dvs_lag.get_and_verify_port_channel_fallback(po_id, True)
        self.dvs_lag.get_and_verify_port_channel_fallback_timeout(po_id, fallback_timeout)

        # remove PortChannel
        self.dvs_lag.remove_port_channel_member(po_id, po_member)
        self.dvs_lag.remove_port_channel(po_id)
        self.dvs_lag.get_and_verify_port_channel(0)


    def test_Portchannel_runner_dynamic_update(self, dvs, testlog):
        po_id = "0003"
        po_member = "Ethernet16"

        # Create PortChannel with default LACP runner options
        self.dvs_lag.create_port_channel(po_id)
        lag_oid = self.dvs_lag.get_and_verify_port_channel(1)[0]
        self.dvs_lag.create_port_channel_member(po_id, po_member)
        lag_member_oid = self.dvs_lag.get_and_verify_port_channel_members(1)[0]
        self.dvs_lag.wait_for_port_channel_runner(po_id, {"min_ports": 1, "fallback": False,
                                                          "fast_rate": False, "active": True})
        teamd_pid = self.dvs_lag.get_port_channel_teamd_pid(po_id)

        # Change every runner option on the existing PortChannel
        self.dvs_lag.update_port_channel(po_id, {"min_links": "2", "fallback": "true",
                                                 "fallback_timeout": "30", "fast_rate": "true",
                                                 "active": "false"})
        self.dvs_lag.wait_for_port_channel_runner(po_id, {"min_ports": 2, "fallback": True,
                                                          "fallback_timeout": 30, "fast_rate": True,
                                                          "active": False})

        # Change only the fallback timeout
        self.dvs_lag.update_port_channel(po_id, {"fallback_timeout": "120"})
        self.dvs_lag.wait_for_port_channel_runner(po_id, {"fallback": True, "fallback_timeout": 120})

        # Removing the options restores the defaults
        for field in ["fallback_timeout", "fallback", "min_links", "active"]:
            self.dvs_lag.remove_port_channel_field(po_id, field)
        self.dvs_lag.update_port_channel(po_id, {"fast_rate": "false"})
        self.dvs_lag.wait_for_port_channel_runner(po_id, {"min_ports": 1, "fallback": False,
                                                          "fallback_timeout": 0, "fast_rate": False,
                                                          "active": True})

        # The PortChannel was updated in place, not recreated
        assert self.dvs_lag.get_port_channel_teamd_pid(po_id) == teamd_pid
        assert self.dvs_lag.get_and_verify_port_channel(1)[0] == lag_oid
        assert self.dvs_lag.get_and_verify_port_channel_members(1)[0] == lag_member_oid

        # remove PortChannel
        self.dvs_lag.remove_port_channel_member(po_id, po_member)
        self.dvs_lag.remove_port_channel(po_id)
        self.dvs_lag.get_and_verify_port_channel(0)


    def test_Portchannel_lacpkey(self, dvs, testlog):
        portchannelNamesAuto = [("PortChannel001", "Ethernet0", 1001),
                            ("PortChannel002", "Ethernet4", 1002),
                            ("PortChannel2", "Ethernet8", 12),
                            ("PortChannel000", "Ethernet12", 1000)]

        portchannelNames = [("PortChannel0003", "Ethernet16", 0),
                            ("PortChannel0004", "Ethernet20", 0),
                            ("PortChannel0005", "Ethernet24", 564)]

        self.cdb = swsscommon.DBConnector(4, dvs.redis_sock, 0)

        # Create PortChannels
        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL")
        fvs = swsscommon.FieldValuePairs(
            [("admin_status", "up"), ("mtu", "9100"), ("oper_status", "up"), ("lacp_key", "auto")])

        for portchannel in portchannelNamesAuto:
            tbl.set(portchannel[0], fvs)

        fvs_no_lacp_key = swsscommon.FieldValuePairs(
            [("admin_status", "up"), ("mtu", "9100"), ("oper_status", "up")])
        tbl.set(portchannelNames[0][0], fvs_no_lacp_key)

        fvs_empty_lacp_key = swsscommon.FieldValuePairs(
            [("admin_status", "up"), ("mtu", "9100"), ("oper_status", "up"), ("lacp_key", "")])
        tbl.set(portchannelNames[1][0], fvs_empty_lacp_key)

        fvs_set_number_lacp_key = swsscommon.FieldValuePairs(
            [("admin_status", "up"), ("mtu", "9100"), ("oper_status", "up"), ("lacp_key", "564")])
        tbl.set(portchannelNames[2][0], fvs_set_number_lacp_key)
        time.sleep(1)

        # Add members to PortChannels
        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL_MEMBER")
        fvs = swsscommon.FieldValuePairs([("NULL", "NULL")])

        for portchannel in itertools.chain(portchannelNames, portchannelNamesAuto):
            tbl.set(portchannel[0] + "|" + portchannel[1], fvs)
        time.sleep(1)

        #  TESTS here that LACP key is valid and equls to the expected LACP key
        #  The expected LACP key in the number at the end of the Port-Channel name with a prefix '1'
        #  teamd may take more than the initial 1s sleep above to publish member state into
        #  `teamdctl ... state dump` (especially on slow/loaded VS test agents). Poll until the
        #  expected JSON shape appears rather than failing on the first attempt with KeyError.
        def _get_lacp_key(portchannel):
            (exit_code, output) = dvs.runcmd("teamdctl " + portchannel[0] + " state dump")
            if exit_code != 0 or not output:
                return None
            try:
                port_state_dump = json.loads(output)
                return port_state_dump["ports"][portchannel[1]]["runner"]["actor_lacpdu_info"]["key"]
            except (ValueError, KeyError, TypeError):
                return None

        polling_config = PollingConfig(polling_interval=1, timeout=30, strict=True)
        for portchannel in itertools.chain(portchannelNames, portchannelNamesAuto):
            def _check_lacp_key(pc=portchannel):
                key = _get_lacp_key(pc)
                return (key == pc[2], key)
            wait_for_result(
                _check_lacp_key,
                polling_config,
                failure_message="teamd LACP key for {} not ready (expected {!r})".format(
                    portchannel[0], portchannel[2]),
            )

        # remove PortChannel members
        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL_MEMBER")
        for portchannel in itertools.chain(portchannelNames, portchannelNamesAuto):
            tbl._del(portchannel[0] + "|" + portchannel[1])
        time.sleep(1)

        # remove PortChannel
        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL")
        for portchannel in itertools.chain(portchannelNames, portchannelNamesAuto):
            tbl._del(portchannel[0])
        time.sleep(1)

    def test_Portchannel_oper_down(self, dvs, testlog):

        self.adb = swsscommon.DBConnector(1, dvs.redis_sock, 0)
        self.cdb = swsscommon.DBConnector(4, dvs.redis_sock, 0)
        self.pdb = swsscommon.DBConnector(0, dvs.redis_sock, 0)

        # Create 4 PortChannels
        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL")
        fvs = swsscommon.FieldValuePairs([("admin_status", "up"),("mtu", "9100"),("oper_status", "up")])

        tbl.set("PortChannel001", fvs)
        time.sleep(1)
        tbl.set("PortChannel002", fvs)
        time.sleep(1)
        tbl.set("PortChannel003", fvs)
        time.sleep(1)
        tbl.set("PortChannel004", fvs)
        time.sleep(1)

        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL_MEMBER")
        fvs = swsscommon.FieldValuePairs([("NULL", "NULL")])
        tbl.set("PortChannel001|Ethernet0", fvs)
        time.sleep(1)
        tbl.set("PortChannel002|Ethernet4", fvs)
        time.sleep(1)
        tbl.set("PortChannel003|Ethernet8", fvs)
        time.sleep(1)
        tbl.set("PortChannel004|Ethernet12", fvs)
        time.sleep(1)

        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL_INTERFACE")
        fvs = swsscommon.FieldValuePairs([("NULL", "NULL")])
        tbl.set("PortChannel001", fvs)
        tbl.set("PortChannel001|40.0.0.0/31", fvs)
        time.sleep(1)
        tbl.set("PortChannel002", fvs)
        tbl.set("PortChannel002|40.0.0.2/31", fvs)
        time.sleep(1)
        tbl.set("PortChannel003", fvs)
        tbl.set("PortChannel003|40.0.0.4/31", fvs)
        time.sleep(1)
        tbl.set("PortChannel004", fvs)
        tbl.set("PortChannel004|40.0.0.6/31", fvs)
        time.sleep(1)

        # check application database
        tbl = swsscommon.Table(self.pdb, "INTF_TABLE:PortChannel001")
        intf_entries = tbl.getKeys()
        assert len(intf_entries) == 1
        assert intf_entries[0] == "40.0.0.0/31"
        tbl = swsscommon.Table(self.pdb, "INTF_TABLE:PortChannel002")
        intf_entries = tbl.getKeys()
        assert len(intf_entries) == 1
        assert intf_entries[0] == "40.0.0.2/31"
        tbl = swsscommon.Table(self.pdb, "INTF_TABLE:PortChannel003")
        intf_entries = tbl.getKeys()
        assert len(intf_entries) == 1
        assert intf_entries[0] == "40.0.0.4/31"
        tbl = swsscommon.Table(self.pdb, "INTF_TABLE:PortChannel004")
        intf_entries = tbl.getKeys()
        assert len(intf_entries) == 1
        assert intf_entries[0] == "40.0.0.6/31"

        # set oper_status for PortChannels
        ps = swsscommon.ProducerStateTable(self.pdb, "LAG_TABLE")
        fvs = swsscommon.FieldValuePairs([("admin_status", "up"),("mtu", "9100"),("oper_status", "up")])
        ps.set("PortChannel001", fvs)
        ps.set("PortChannel002", fvs)
        ps.set("PortChannel003", fvs)
        ps.set("PortChannel004", fvs)
        time.sleep(1)

        dvs.runcmd("arp -s 40.0.0.1 00:00:00:00:00:01")
        time.sleep(1)
        dvs.runcmd("arp -s 40.0.0.3 00:00:00:00:00:03")
        time.sleep(1)
        dvs.runcmd("arp -s 40.0.0.5 00:00:00:00:00:05")
        time.sleep(1)
        dvs.runcmd("arp -s 40.0.0.7 00:00:00:00:00:07")
        time.sleep(1)

        ps = swsscommon.ProducerStateTable(self.pdb, "ROUTE_TABLE")
        fvs = swsscommon.FieldValuePairs([("nexthop","40.0.0.1,40.0.0.3,40.0.0.5,40.0.0.7"),
                                          ("ifname", "PortChannel001,PortChannel002,PortChannel003,PortChannel004")])
        ps.set("2.2.2.0/24", fvs)
        time.sleep(1)

        # check if route has propagated to ASIC DB
        re_tbl = swsscommon.Table(self.adb, "ASIC_STATE:SAI_OBJECT_TYPE_ROUTE_ENTRY")

        found_route = False
        for key in re_tbl.getKeys():
            route = json.loads(key)
            if route["dest"] == "2.2.2.0/24":
               found_route = True
               break

        assert found_route

        # check if route points to next hop group
        nhg_tbl = swsscommon.Table(self.adb, "ASIC_STATE:SAI_OBJECT_TYPE_NEXT_HOP_GROUP")
        (status, fvs) = re_tbl.get(key)
        for v in fvs:
            if v[0] == "SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID":
                nhg_id = v[1]

        (status, fvs) = nhg_tbl.get(nhg_id)
        assert status

        # check if next hop group consists of 4 members
        nhg_member_tbl = swsscommon.Table(self.adb, "ASIC_STATE:SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER")
        keys = nhg_member_tbl.getKeys()
        assert len(keys) == 4

        for key in keys:
            (status, fvs) = nhg_member_tbl.get(key)
            for v in fvs:
                if v[0] == "SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID":
                    assert v[1] == nhg_id

        # bring PortChannel down
        dvs.servers[0].runcmd("ip link set down dev eth0")
        time.sleep(1)
        ps = swsscommon.ProducerStateTable(self.pdb, "LAG_TABLE")
        fvs = swsscommon.FieldValuePairs([("admin_status", "up"),("mtu", "9100"),("oper_status", "down")])
        ps.set("PortChannel001", fvs)
        time.sleep(1)

        # check if next hop group consists of 3 member
        keys = nhg_member_tbl.getKeys()
        assert len(keys) == 3

        # remove route entry
        ps = swsscommon.ProducerStateTable(self.pdb, "ROUTE_TABLE")
        ps._del("2.2.2.0/24")
        time.sleep(1)

        # remove IP address
        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL_INTERFACE")
        tbl._del("PortChannel001|40.0.0.0/31")
        tbl._del("PortChannel002|40.0.0.2/31")
        tbl._del("PortChannel003|40.0.0.4/31")
        tbl._del("PortChannel004|40.0.0.6/31")
        time.sleep(1)

        # check application database
        tbl = swsscommon.Table(self.pdb, "INTF_TABLE:PortChannel001")
        intf_entries = tbl.getKeys()
        assert len(intf_entries) == 0

        tbl = swsscommon.Table(self.pdb, "INTF_TABLE:PortChannel002")
        intf_entries = tbl.getKeys()
        assert len(intf_entries) == 0

        tbl = swsscommon.Table(self.pdb, "INTF_TABLE:PortChannel003")
        intf_entries = tbl.getKeys()
        assert len(intf_entries) == 0

        tbl = swsscommon.Table(self.pdb, "INTF_TABLE:PortChannel004")
        intf_entries = tbl.getKeys()
        assert len(intf_entries) == 0

        # remove router interfaces
        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL_INTERFACE")
        tbl._del("PortChannel001")
        tbl._del("PortChannel002")
        tbl._del("PortChannel003")
        tbl._del("PortChannel004")
        time.sleep(1)

        # check application database
        tbl = swsscommon.Table(self.pdb, "INTF_TABLE")
        intf_entries = tbl.getKeys()
        assert len(intf_entries) == 0

        # remove PortChannel members
        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL_MEMBER")
        tbl._del("PortChannel001|Ethernet0")
        tbl._del("PortChannel002|Ethernet4")
        tbl._del("PortChannel003|Ethernet8")
        tbl._del("PortChannel004|Ethernet12")
        time.sleep(1)

        # remove PortChannel
        tbl = swsscommon.Table(self.cdb, "PORTCHANNEL")
        tbl._del("PortChannel001")
        tbl._del("PortChannel002")
        tbl._del("PortChannel003")
        tbl._del("PortChannel004")
        time.sleep(1)

        # Restore eth0 up
        dvs.servers[0].runcmd("ip link set up dev eth0")
        time.sleep(1)

    def test_Portchannel_tpid(self, dvs, testlog):
        adb = swsscommon.DBConnector(1, dvs.redis_sock, 0)
        cdb = swsscommon.DBConnector(4, dvs.redis_sock, 0)
        pdb = swsscommon.DBConnector(0, dvs.redis_sock, 0)

        # Create PortChannel
        tbl = swsscommon.Table(cdb, "PORTCHANNEL")
        fvs = swsscommon.FieldValuePairs([("admin_status", "up"),("mtu", "9100"),("tpid", "0x9200")])

        tbl.set("PortChannel002", fvs)
        time.sleep(1)

        # set oper_status for PortChannels
        ps = swsscommon.ProducerStateTable(pdb, "LAG_TABLE")
        fvs = swsscommon.FieldValuePairs([("admin_status", "up"),("mtu", "9100"),("tpid", "0x9200"),("oper_status", "up")])
        ps.set("PortChannel002", fvs)
        time.sleep(1)

        # Check ASIC DB
        # get TPID and validate it to be 0x9200 (37376). The TPID write travels
        # CONFIG_DB -> APPL_DB -> orchagent -> ASIC_DB; on slow VS hosts this
        # round-trip can exceed the previous static 1s sleep. Poll until the
        # ASIC entry reflects the configured TPID instead of asserting once.
        atbl = swsscommon.Table(adb, "ASIC_STATE:SAI_OBJECT_TYPE_LAG")

        def _check_tpid():
            keys = atbl.getKeys()
            if not keys:
                return (False, None)
            (status, fvs) = atbl.get(keys[0])
            if not status:
                return (False, None)
            for fv in fvs:
                if fv[0] == "SAI_LAG_ATTR_TPID":
                    return (fv[1] == "37376", fv[1])
            return (False, None)

        wait_for_result(
            _check_tpid,
            PollingConfig(polling_interval=1, timeout=30, strict=True),
            failure_message="ASIC_DB SAI_LAG_ATTR_TPID did not reach 37376 in time",
        )

        # remove port channel
        tbl = swsscommon.Table(cdb, "PORTCHANNEL")
        tbl._del("PortChannel0002")
        time.sleep(1)

    def test_portchannel_member_netdev_oper_status(self, dvs, testlog):
        config_db = swsscommon.DBConnector(swsscommon.CONFIG_DB, dvs.redis_sock, 0)
        state_db = swsscommon.DBConnector(swsscommon.STATE_DB, dvs.redis_sock, 0)
        app_db = swsscommon.DBConnector(swsscommon.APPL_DB, dvs.redis_sock, 0)

        # create port-channel
        tbl = swsscommon.Table(config_db, "PORTCHANNEL")
        fvs = swsscommon.FieldValuePairs([("admin_status", "up"),("mtu", "9100"),("oper_status", "up")])
        tbl.set("PortChannel111", fvs)

        # set port-channel oper status
        tbl = swsscommon.ProducerStateTable(app_db, "LAG_TABLE")
        fvs = swsscommon.FieldValuePairs([("admin_status", "up"),("mtu", "9100"),("oper_status", "up")])
        tbl.set("PortChannel111", fvs)

        # add members to port-channel
        tbl = swsscommon.Table(config_db, "PORTCHANNEL_MEMBER")
        fvs = swsscommon.FieldValuePairs([("NULL", "NULL")])
        tbl.set("PortChannel111|Ethernet0", fvs)
        tbl.set("PortChannel111|Ethernet4", fvs)

        # wait for port-channel netdev creation
        time.sleep(1)

        # set netdev oper status
        (exitcode, _) = dvs.runcmd("ip link set up dev Ethernet0")
        assert exitcode == 0, "ip link set failed"

        (exitcode, _) = dvs.runcmd("ip link set up dev Ethernet4")
        assert exitcode == 0, "ip link set failed"

        (exitcode, _) = dvs.runcmd("ip link set dev PortChannel111 carrier on")
        assert exitcode == 0, "ip link set failed"

        # verify port-channel members netdev oper status. The portmgr netlink listener
        # may take more than the 1s waited above to propagate the carrier change to
        # STATE_DB, especially on busy CI agents. Poll until the field flips to "up".
        tbl = swsscommon.Table(state_db, "PORT_TABLE")

        def _check_netdev_oper_up(port):
            def _poll():
                status, fvs = tbl.get(port)
                if not status:
                    return (False, {})
                d = dict(fvs)
                return (d.get('netdev_oper_status') == 'up', d)
            return _poll

        wait_for_result(
            _check_netdev_oper_up("Ethernet0"),
            PollingConfig(polling_interval=1, timeout=30, strict=True),
            failure_message="Ethernet0 netdev_oper_status did not become 'up' in time",
        )
        wait_for_result(
            _check_netdev_oper_up("Ethernet4"),
            PollingConfig(polling_interval=1, timeout=30, strict=True),
            failure_message="Ethernet4 netdev_oper_status did not become 'up' in time",
        )

        # verify a PORT_TABLE entry containing the PortChannel is NOT created
        # in APPDB (sonic-buildimage Issue #21688)
        tbl = swsscommon.Table(app_db, "PORT_TABLE")
        status, _ = tbl.get("PortChannel111")
        assert status is False

        # remove port-channel members
        tbl = swsscommon.Table(config_db, "PORTCHANNEL_MEMBER")
        tbl._del("PortChannel111|Ethernet0")
        tbl._del("PortChannel111|Ethernet4")

        # remove port-channel
        tbl = swsscommon.Table(config_db, "PORTCHANNEL")
        tbl._del("PortChannel111")

        # wait for port-channel deletion
        time.sleep(1)

# Add Dummy always-pass test at end as workaroud
# for issue when Flaky fail on final test it invokes module tear-down before retrying
def test_nonflaky_dummy():
    pass
