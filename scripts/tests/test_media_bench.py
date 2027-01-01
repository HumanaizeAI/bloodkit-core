import json
import sys
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from benchmarks.media import bench


class MediaTests(unittest.TestCase):
    def setUp(self):
        for name in ("control", "time", "subprocess.Popen", "tempfile.TemporaryDirectory", "run_probe"):
            self.enterContext(patch(f"{bench.__name__}.{name}"))
        bench.tempfile.TemporaryDirectory.return_value.__enter__.return_value = "scratch"
        bench.subprocess.Popen.return_value.poll.return_value = None
        bench.time.monotonic.side_effect = iter(range(100))

    def run_trial(self, total=320, during=295, workload="voice", code=0, raw=None, **changes):
        samples, warmup, interval = bench.WORKLOADS[workload]
        report = dict(schema_version=1, gomaxprocs=2, audio_frame_duration_ms=20,
                      publisher_join_ms=1, subscriber_join_ms=2, publish_to_first_audio_rtp_ms=30,
                      audio_packets_received=total, audio_packets_during_samples=during,
                      data_rtt=dict(samples=samples, warmup_samples=warmup, interval_ms=interval,
                                    p50_ms=1, p95_ms=2),
                      cancel=dict(ack_rtt_ms=1, stale_acks_ignored=1))
        report["data_rtt"].update(changes.pop("rtt", {}))
        report.update(changes)
        stdout = json.dumps(report).encode() if raw is None else raw
        rows = [(0, 0, 1), (3, 1, 2), (7, 2, 3)]
        bench.run_probe.return_value = code, stdout, "/private/probe log", rows, 1
        return bench.trial("server", "native", "probe", workload, False, Mock(return_value=(0, 1)))

    def test_voice(self):
        self.assertTrue(self.run_trial(256, 236)["valid"])
        for counts in [(1, 0), (320, 0), (320, 1), (320, 235), (255, 236), (300, 301)]:
            with self.subTest(counts=counts):
                self.assertFalse(self.run_trial(*counts)["valid"])

    def test_short_intervals(self):
        self.assertTrue(self.run_trial(1, 0, "startup")["valid"])
        self.assertFalse(self.run_trial(0, 0, "startup")["valid"])
        self.assertTrue(self.run_trial(130, 125, "data")["valid"])
        self.assertFalse(self.run_trial(130, 1, "data")["valid"])

    def test_invalid_reports(self):
        for changes in (dict(raw=b"{"), dict(raw=b"[]"), dict(raw=b"{}"), dict(cancel=None),
                        dict(cancel=dict(ack_rtt_ms=1, stale_acks_ignored=True)),
                        dict(rtt=dict(samples=59)), dict(rtt=dict(interval_ms=5)),
                        dict(rtt=dict(warmup_samples=4)), dict(rtt=dict(p95_ms=0)),
                        dict(during=True), dict(total=320.5), dict(publisher_join_ms=float("nan")),
                        dict(audio_frame_duration_ms=10), dict(subscriber_join_ms="/private/log")):
            with self.subTest(changes=changes):
                self.assertFalse(self.run_trial(**changes)["valid"])

    def test_failures_counted_without_diagnostics(self):
        trials = [self.run_trial(), self.run_trial(code=1), self.run_trial(raw=b"/private/log")]
        bench.run_probe.side_effect = RuntimeError("/private/probe timed out")
        trials.append(self.run_trial())
        summary = bench.summarize(trials)
        self.assertEqual((summary["attempts"], summary["passed"]), (4, 1))
        self.assertEqual(sum(summary["errors"].values()), 3)
        self.assertNotIn("/private", json.dumps([trials, summary]))


if __name__ == "__main__":
    unittest.main()
