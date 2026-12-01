#!/usr/bin/env python3
"""Run real fdbsyncd producer/consumer ownership contracts with isolated Redis.

Requires built tests_fdbsyncd production objects, gtest and SWSS dependencies.
No mock DB, ProducerStateTable, SubscriberStateTable or warm helper is linked.
"""
import json
from pathlib import Path
import subprocess
import tempfile
import time

root = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory(prefix="fdb-kernel-lease-") as directory:
    work = Path(directory)
    socket = work / "redis.sock"
    config = json.loads((root / "tests/mock_tests/database_config.json").read_text())
    for instance in config["INSTANCES"].values():
        instance.update(hostname="127.0.0.1", port=0, unix_socket_path=str(socket))
    config_file = work / "database_config.json"
    config_file.write_text(json.dumps(config))
    server = subprocess.Popen(["redis-server", "--port", "0", "--unixsocket", str(socket),
                               "--save", "", "--appendonly", "no", "--notify-keyspace-events", "KEA"],
                              stdout=subprocess.DEVNULL)
    try:
        deadline = time.monotonic() + 5
        while not socket.exists():
            if server.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("Private Redis failed to start")
            time.sleep(0.01)
        objects = root / "tests/mock_tests"
        binary = work / "kernel-lease-tests"
        subprocess.run([
            "g++", "-std=c++14", "-O0", "-g", "-DNDEBUG",
            *["-I" + str(p) for p in [root, root / "fdbsyncd", root / "lib",
                                      root / "warmrestart", Path("/usr/include/swss"),
                                      Path("/usr/include/libnl3")]],
            str(root / "tests/integration/fdbsyncd_kernel_lease_redis.cpp"),
            str(objects / "tests_fdbsyncd-fdbsync.o"),
            str(objects / "tests_fdbsyncd-warmRestartAssist.o"),
            "-lswsscommon", "-lnl-nf-3", "-lnl-route-3", "-lnl-genl-3", "-lnl-3",
            "-lhiredis", "-lgtest", "-lpthread", "-o", str(binary)], check=True)
        # The test owns every DB in this private instance and flushes only it.
        subprocess.run([str(binary), str(config_file)], check=True)
    finally:
        server.terminate()
        server.wait(timeout=5)
