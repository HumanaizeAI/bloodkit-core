"""Exercise a failure, a passing retry and removal from a fresh checkout."""
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ci_failures as guards


class FailureTests(unittest.TestCase):
    def test_promote_only_after_success(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'scripts').mkdir()
            registry = root / 'scripts/regression-tests.json'
            registry.write_text('[]')
            source = root / 'case.blood'
            source.write_text('namespace bloodkit.worker\ntest "budget" { assert used == 1 }')
            log = ('bloodkit.worker.budget (depth 0, Direct) native\n'
                   '  fail cases=1: blood failure: private data /tmp/example\n')
            command = [sys.executable, '-c', f'import sys;print({log!r});sys.exit(7)']
            self.assertEqual(guards.run(root, command), 7)
            cache = root / 'dist/failed-tests.txt'
            self.assertRegex(cache.read_text(), r'^[a-f0-9]{64}\n$')
            self.assertEqual(json.loads(registry.read_text()), [])
            self.assertEqual(guards.run(root, [sys.executable, '-c', 'pass']), 0)
            self.assertEqual(json.loads(registry.read_text()), ['bloodkit.worker.budget'])
            cache.unlink()
            source.write_text('namespace bloodkit.worker\n// test "budget" {}')
            self.assertEqual(guards.run(root, []), 1)

    def test_unknown_diagnostic_never_becomes_a_rule(self):
        self.assertEqual(list(guards.failures(['unknown\n', '  fail cases=1: x\n'], {})), [])


if __name__ == '__main__':
    unittest.main()
