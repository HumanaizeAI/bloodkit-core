"""Create a single-use, loopback-only example config. Never print credentials."""
import argparse
import json
import os
from pathlib import Path
import secrets


def create(path: Path, port: int) -> None:
    if not 1 <= port <= 65535:
        raise ValueError("port must be in 1..65535")
    config = {
        "bind_host": "127.0.0.1",
        "node_ip": "127.0.0.1",
        "http_port": port,
        "tenants": [{
            "tenant_id": "example",
            "api_key": secrets.token_hex(12),
            "api_secret": secrets.token_hex(32),
            "agent_name": "example-agent",
            "max_rooms": 2,
        }],
        "metrics_user": "monitor",
        "metrics_pass": secrets.token_hex(32),
    }
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_EXCL | os.O_CREAT, 0o600), "w") as f:
        json.dump(config, f, indent=2)
        f.write("\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", type=Path, help="a new file outside your source tree")
    parser.add_argument("--port", type=int, default=7880)
    options = parser.parse_args()
    try:
        create(options.path, options.port)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
