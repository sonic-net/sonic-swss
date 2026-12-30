import pytest
from swsscommon import swsscommon
from dvslib.dvs_database import DVSDatabase
from dvslib.dvs_common import PollingConfig

DVS_ENV = ["HWSKU=brcm_gearbox_breakout_vs"]


class GearboxBreakout(object):
    def __init__(self, dvs):
        db = swsscommon.DBConnector(swsscommon.APPL_DB, dvs.redis_sock, 0)
        t = swsscommon.Table(db, "_GEARBOX_TABLE")
        assert len(t.getKeys()) > 0
        sr = t.getTableNameSeparator()

        self.phys = {}
        phy_table = swsscommon.Table(db, sr.join([t.getKeyName(""), "phy"]))
        for i in [x for x in phy_table.getKeys() if sr not in x]:
            (status, fvs) = phy_table.get(i)
            assert status == True
            self.phys[i] = {"attrs": dict(fvs)}

            port_table = swsscommon.Table(db, sr.join([phy_table.getKeyName(i), "ports"]))
            port_list = [x for x in port_table.getKeys() if sr not in x]
            self.phys[i]["port_table"] = port_table
            self.phys[i]["ports"] = {}
            for j in port_list:
                (status, fvs) = port_table.get(j)
                assert status == True
                self.phys[i]["ports"][j] = dict(fvs)

            lane_table = swsscommon.Table(db, sr.join([phy_table.getKeyName(i), "lanes"]))
            lane_list = [x for x in lane_table.getKeys() if sr not in x]
            self.phys[i]["lanes"] = {}
            for j in lane_list:
                (status, fvs) = lane_table.get(j)
                assert status == True
                self.phys[i]["lanes"][j] = dict(fvs)

        self.interfaces = {}
        intf_table = swsscommon.Table(db, sr.join([t.getKeyName(""), "interface"]))
        for i in [x for x in intf_table.getKeys() if sr not in x]:
            (status, fvs) = intf_table.get(i)
            assert status == True
            self.interfaces[i] = dict(fvs)


class BreakoutGBAsic(DVSDatabase):
    def __init__(self, dvs, gearbox):
        super().__init__(swsscommon.GB_ASIC_DB, dvs.redis_sock)
        polling = PollingConfig(polling_interval=1, timeout=30, strict=True)
        port_table = "ASIC_STATE:SAI_OBJECT_TYPE_PORT"
        connector_table = "ASIC_STATE:SAI_OBJECT_TYPE_PORT_CONNECTOR"

        self.wait_for_n_keys(
            "ASIC_STATE:SAI_OBJECT_TYPE_SWITCH", len(gearbox.phys),
            polling_config=polling)
        port_oids = self.wait_for_n_keys(
            port_table, 2 * len(gearbox.interfaces), polling_config=polling)
        connector_oids = self.wait_for_n_keys(
            connector_table, len(gearbox.interfaces), polling_config=polling)

        connector_pairs = {}
        for oid in connector_oids:
            attrs = self.wait_for_fields(
                connector_table, oid,
                ["SAI_PORT_CONNECTOR_ATTR_SYSTEM_SIDE_PORT_ID",
                 "SAI_PORT_CONNECTOR_ATTR_LINE_SIDE_PORT_ID"],
                polling_config=polling)
            pair = (attrs["SAI_PORT_CONNECTOR_ATTR_SYSTEM_SIDE_PORT_ID"],
                    attrs["SAI_PORT_CONNECTOR_ATTR_LINE_SIDE_PORT_ID"])
            assert pair not in connector_pairs, "Duplicate gearbox connector"
            connector_pairs[pair] = oid

        # Tie each hardware pair to its canonical interface name as well as
        # its lane lists, so swapped or reused breakout ports cannot pass.
        counters_db = DVSDatabase(swsscommon.GB_COUNTERS_DB, dvs.redis_sock)
        names = [intf["name"] + suffix
                 for intf in gearbox.interfaces.values()
                 for suffix in ("_system", "_line")]
        name_map = counters_db.wait_for_fields(
            "COUNTERS_PORT_NAME_MAP", "", names, polling_config=polling)

        self.ports = {}
        used_ports = set()
        used_connectors = set()
        for key, intf in gearbox.interfaces.items():
            pair = (name_map[intf["name"] + "_system"],
                    name_map[intf["name"] + "_line"])
            assert pair in connector_pairs, "Missing connector for {}".format(key)
            used_connectors.add(connector_pairs[pair])
            for oid, lanes_field in zip(pair, ("system_lanes", "line_lanes")):
                assert oid in port_oids, "Missing gearbox port for {}".format(key)
                assert oid not in used_ports, "Gearbox port reused by {}".format(key)
                used_ports.add(oid)
                attrs = self.wait_for_fields(
                    port_table, oid, ["SAI_PORT_ATTR_HW_LANE_LIST"],
                    polling_config=polling)
                count, lanes = attrs["SAI_PORT_ATTR_HW_LANE_LIST"].split(":", 1)
                actual_lanes = [int(lane) for lane in lanes.split(",")]
                expected_lanes = [int(lane) for lane in intf[lanes_field].split(",")]
                assert int(count) == len(actual_lanes) == len(expected_lanes)
                assert sorted(actual_lanes) == sorted(expected_lanes), key
            # The index is shared by breakout ports; keep the unique alias key.
            self.ports[key] = pair

        assert used_ports == set(port_oids)
        assert used_connectors == set(connector_oids)


@pytest.fixture(scope="module")
def gearbox(dvs):
    return GearboxBreakout(dvs)


@pytest.fixture(scope="module")
def gbasic(dvs, gearbox):
    return BreakoutGBAsic(dvs, gearbox)


class TestGearboxBreakout(object):
    def test_BreakoutPortsCreated(self, gearbox, gbasic, testlog):
        """Every interface must reach SAI, including those sharing an index."""
        assert set(gbasic.ports) == set(gearbox.interfaces)

    def test_AllInterfacesPresent(self, gearbox, testlog):
        """All three interfaces must be present despite two sharing an index."""
        assert len(gearbox.interfaces) == 3

    def test_InterfaceKeysAreAliases(self, gearbox, testlog):
        """Interface DB keys must match their alias field."""
        for key, fvs in gearbox.interfaces.items():
            assert "alias" in fvs
            assert key == fvs["alias"]

    def test_BreakoutSharedIndexDistinctKeys(self, gearbox, testlog):
        """Two interfaces sharing an index must have distinct DB keys."""
        index_to_keys = {}
        for key, fvs in gearbox.interfaces.items():
            idx = fvs.get("index")
            index_to_keys.setdefault(idx, []).append(key)

        shared = {idx: keys for idx, keys in index_to_keys.items() if len(keys) > 1}
        assert len(shared) > 0, "Expected at least one shared index for breakout test"
        for idx, keys in shared.items():
            assert len(keys) == len(set(keys)), \
                "Duplicate DB keys for index {}: {}".format(idx, keys)

    def test_PhyPortKeysAreAliases(self, gearbox, testlog):
        """Phy port DB keys must match their alias field."""
        for phy_id, phy in gearbox.phys.items():
            for port_key, port_fvs in phy["ports"].items():
                assert "alias" in port_fvs
                assert port_key == port_fvs["alias"]

    def test_PhyPortBreakoutDistinctKeys(self, gearbox, testlog):
        """Two phy ports sharing an index must have distinct DB keys."""
        for phy_id, phy in gearbox.phys.items():
            index_to_keys = {}
            for port_key, port_fvs in phy["ports"].items():
                idx = port_fvs.get("index")
                index_to_keys.setdefault(idx, []).append(port_key)

            shared = {idx: keys for idx, keys in index_to_keys.items() if len(keys) > 1}
            assert len(shared) > 0, \
                "Expected at least one shared port index for breakout test in phy {}".format(phy_id)
            for idx, keys in shared.items():
                assert len(keys) == len(set(keys)), \
                    "Duplicate port DB keys for index {} in phy {}: {}".format(idx, phy_id, keys)

    def test_SanityCheckWithAlias(self, gearbox, testlog):
        """Each interface's alias must exist as a key in the phy port table."""
        for intf_key, intf_fvs in gearbox.interfaces.items():
            phy_id = intf_fvs["phy_id"]
            assert phy_id in gearbox.phys

            alias = intf_fvs["alias"]
            assert alias in gearbox.phys[phy_id]["ports"], \
                "Interface alias '{}' not found in phy {} ports".format(alias, phy_id)

            for lane in intf_fvs["system_lanes"].split(','):
                assert lane in gearbox.phys[phy_id]["lanes"]
            for lane in intf_fvs["line_lanes"].split(','):
                assert lane in gearbox.phys[phy_id]["lanes"]


def test_nonflaky_dummy():
    pass
