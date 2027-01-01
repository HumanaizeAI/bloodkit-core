"""Check local identifiers in a synthetic export without running Gitleaks."""
from contextlib import redirect_stderr
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import check_release


class ReleaseTests(unittest.TestCase):
    def test_home_paths_in_docs_and_benchmark_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "export"
            bench = root / "benchmarks"
            bench.mkdir(parents=True)
            (root / "links.md").write_text("https://example.invalid/users/sample")
            (root / "README.md").write_text("Home is `/home/" + "fake-user`")
            (bench / "README.md").write_text("Built in /Users/" + "Fake User/bin")
            artifact = {"path": "/Users/" + "Éxample/bin/probe"}
            (bench / "results.json").write_text(json.dumps({"artifacts": {"probe": artifact}}))
            report = Path(tmp) / "report.json"
            report.write_text("[]")
            errors = io.StringIO()
            with patch.object(check_release.subprocess, "run") as scan, redirect_stderr(errors):
                scan.return_value.returncode = 0
                self.assertTrue(check_release.check(root, report))
            self.assertEqual(errors.getvalue().splitlines(), [
                "BKREL001 README.md possible private identifier",
                "BKREL001 benchmarks/README.md possible private identifier",
                "BKREL001 benchmarks/results.json possible private identifier",
            ])


if __name__ == "__main__":
    unittest.main()
