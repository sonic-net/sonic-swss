import json
from pathlib import Path

import pytest
from swsscommon import swsscommon


@pytest.fixture(scope="module", autouse=True)
def p4rt_db_config(dvs, tmp_path_factory):
    db_config = swsscommon.SonicDBConfig
    config = json.loads(Path(db_config.DEFAULT_SONIC_DB_CONFIG_FILE).read_text())
    instance = config["DATABASES"]["APPL_DB"]["instance"]
    config["INSTANCES"][instance]["unix_socket_path"] = dvs.redis_sock
    config_path = tmp_path_factory.mktemp("p4rt-redis") / "database_config.json"
    config_path.write_text(json.dumps(config))

    # ZMQ uses the database name from the connector. Resolve that name
    # to this DVS's socket for the lifetime of the test module.
    db_config.reset()
    try:
        db_config.initialize(str(config_path))
        yield
    finally:
        db_config.reset()
