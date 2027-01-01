import os


DVS_ENV = ["SWSS_DISABLE_P4RT_ZMQ=1"]


def test_p4rt_zmq_listener_can_be_disabled_at_startup(dvs):
    """Start a ready switch without creating the dedicated P4Runtime socket."""
    assert not os.path.lexists(dvs.p4orch_zmq_sock)
