"""Exercise the documented startup path without a microphone or an outside connection."""
import base64
import http.client
import json
from pathlib import Path
import socket
import stat
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from local_config import create


class Loopback(unittest.TestCase):
    def test_local_server(self):
        with tempfile.TemporaryDirectory() as tmp:
            cfg = Path(tmp) / "test.json"
            with socket.socket() as sock:
                sock.bind(("127.0.0.1", 0))
                port = sock.getsockname()[1]
            create(cfg, port)
            self.assertEqual(stat.S_IMODE(cfg.stat().st_mode), 0o600)
            with self.assertRaises(FileExistsError):
                create(cfg, port)
            settings = json.loads(cfg.read_text())
            self.assertEqual(settings["bind_host"], "127.0.0.1")
            self.assertEqual(settings["node_ip"], "127.0.0.1")
            cmd = [ROOT / "dist/bloodkit-host", "--config", cfg]
            cfg.chmod(0o644)
            rejected = subprocess.run(cmd, capture_output=True, timeout=10)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn(b"0600", rejected.stderr)
            cfg.chmod(0o600)
            with subprocess.Popen(cmd, stdout=subprocess.DEVNULL) as host:
                try:
                    def get(path, headers=None):
                        client = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
                        try:
                            client.request("GET", path, headers=headers or {})
                            reply = client.getresponse()
                            return reply.status, reply.read()
                        finally:
                            client.close()
                    deadline = time.monotonic() + 10
                    while True:
                        try:
                            status, body = get("/")
                            break
                        except ConnectionRefusedError:
                            if host.poll() is not None or time.monotonic() >= deadline:
                                self.fail("local host did not start")
                            try:
                                host.wait(timeout=0.02)
                            except subprocess.TimeoutExpired:
                                pass
                    self.assertEqual((status, body.strip()), (200, b"OK"))
                    self.assertEqual(get("/metrics")[0], 401)
                    pair = f'{settings["metrics_user"]}:{settings["metrics_pass"]}'
                    auth = base64.b64encode(pair.encode()).decode()
                    status, metrics = get("/metrics", {"Authorization": "Basic " + auth})
                    self.assertEqual(status, 200)
                    self.assertTrue(metrics.strip())
                finally:
                    if host.poll() is None:
                        host.terminate()
                        try:
                            host.wait(timeout=5)
                        except subprocess.TimeoutExpired:
                            host.kill()


if __name__ == "__main__":
    unittest.main()
