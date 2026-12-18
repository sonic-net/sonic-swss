import json

from dvslib.dvs_common import wait_for_result, PollingConfig

class DVSLag(object):
    def __init__(self, adb, cdb, dvs):
        self.asic_db = adb
        self.config_db = cdb
        self.dvs = dvs

    def create_port_channel(self, lag_id, admin_status="up", mtu="1500", fast_rate=False,
                            fallback=None, fallback_timeout=None, active=None):
        lag = "PortChannel{}".format(lag_id)
        lag_entry = {"admin_status": admin_status, "mtu": mtu, "fast_rate": str(fast_rate).lower()}
        if fallback is not None:
            lag_entry["fallback"] = str(fallback).lower()
        if fallback_timeout is not None:
            lag_entry["fallback_timeout"] = str(fallback_timeout)
        if active is not None:
            lag_entry["active"] = str(active).lower()
        self.config_db.create_entry("PORTCHANNEL", lag, lag_entry)

    def update_port_channel(self, lag_id, lag_entry):
        lag = "PortChannel{}".format(lag_id)
        self.config_db.update_entry("PORTCHANNEL", lag, lag_entry)

    def remove_port_channel_field(self, lag_id, field):
        lag = "PortChannel{}".format(lag_id)
        self.config_db.delete_field("PORTCHANNEL", lag, field)

    def remove_port_channel(self, lag_id):
        lag = "PortChannel{}".format(lag_id)
        self.config_db.delete_entry("PORTCHANNEL", lag)

    def create_port_channel_member(self, lag_id, interface):
        member = "PortChannel{}|{}".format(lag_id, interface)
        member_entry = {"NULL": "NULL"}
        self.config_db.create_entry("PORTCHANNEL_MEMBER", member, member_entry)

    def remove_port_channel_member(self, lag_id, interface):
        member = "PortChannel{}|{}".format(lag_id, interface)
        self.config_db.delete_entry("PORTCHANNEL_MEMBER", member)

    def get_and_verify_port_channel_members(self, expected_num):
        return self.asic_db.wait_for_n_keys("ASIC_STATE:SAI_OBJECT_TYPE_LAG_MEMBER", expected_num)

    def get_and_verify_port_channel(self, expected_num):
        return self.asic_db.wait_for_n_keys("ASIC_STATE:SAI_OBJECT_TYPE_LAG", expected_num)

    def dump_portchannel(self, lag_id):
        lag = "PortChannel{}".format(lag_id)
        output = self.dvs.runcmd("teamdctl {} state dump".format(lag))[1]
        port_state_dump = json.loads(output)
        return port_state_dump

    def get_and_verify_port_channel_fast_rate(self, lag_id, fast_rate):
        assert self.dump_portchannel(lag_id)["runner"]["fast_rate"] == fast_rate

    def get_and_verify_port_channel_fallback(self, lag_id, fallback):
        assert self.dump_portchannel(lag_id)["runner"]["fallback"] == fallback

    def get_and_verify_port_channel_fallback_timeout(self, lag_id, fallback_timeout):
        assert self.dump_portchannel(lag_id)["runner"]["fallback_timeout"] == fallback_timeout

    def get_and_verify_port_channel_active(self, lag_id, active):
        assert self.dump_portchannel(lag_id)["runner"]["active"] == active

    def wait_for_port_channel_runner(self, lag_id, expected):
        """Wait until the teamd runner state matches every item in `expected`."""
        def _access_function():
            runner = self.dump_portchannel(lag_id)["runner"]
            return (all(runner.get(k) == v for k, v in expected.items()), runner)

        wait_for_result(_access_function, PollingConfig(polling_interval=0.5, timeout=10, strict=True))

    def get_port_channel_teamd_pid(self, lag_id):
        return self.dump_portchannel(lag_id)["setup"]["pid"]
