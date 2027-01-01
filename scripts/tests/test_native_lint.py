"""Exercise each rule against the real implementation with one regression restored."""
import re
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from lint_native import FILES, lint


class NativeLintTests(unittest.TestCase):
    def setUp(self):
        self.sources = {path: path.read_text() for path in FILES}

    def codes(self):
        return {code for _, _, code, _ in lint(self.sources)}

    def test_clean_and_formatting(self):
        self.assertEqual(self.codes(), set())
        for path, body in self.sources.items():
            self.sources[path] = body.replace('if ', 'if  ').replace(' || ', ' || // wrapped\n    ')
        self.assertEqual(self.codes(), set())

    def test_original_failures(self):
        cases = [
            ('BK019', 'data.len() > MAX_DATA_MESSAGE { return !reliable }', 'false { return false }'),
            ('BK020', 'pthread_once(&g_sctp_once, bk_sctp_init);', ''),
            ('BK021', 'parse_negotiated_rtp(', 'parse_rtp_with_ext_id('),
            ('BK022', 'NativeWebRtc.tcp_poll_fd(ps.handle)', '-1'),
            ('BK022', 'NativeWebRtc.tcp_poll_fd(ss.handle)', '-1'),
            ('BK025', 's->ice = juice_create(&cfg);',
             's->ice = juice_create(&cfg); juice_get_local_description(s->ice, buf, size);'),
            ('BK022', 'if fd >= 0 {', 'if false {'),
            ('BK023', 'if (waiting_for_client_route(s)) return 1;', ''),
            ('BK023', '!s->dtls_ready && waiting_for_client_route(s)', '0'),
            ('BK024', 'BIO_set_callback_ex(s->wbio, keep_dtls_datagrams);', ''),
            ('BK001', '!c.proto_mode || ', ''),
            ('BK002', '!room.participants.contains(c.identity) || ', ''),
            ('BK003', 'published_tracks.is_empty()', 'closed'),
            ('BK003', 'track.source != MICROPHONE_SOURCE', 'track.source == 0'),
            ('BK004', 'd.native_inboxes[slot].input = .Overflowed', ''),
            ('BK004', '(ps.dc_state() & 8) != 0', 'false'),
            ('BK017', '("lk.agent.state", "speaking")', '("lk.agent.state", "listening")'),
            ('BK017', 'd.native_playback(active, now_ms)', ''),
            ('BK017', 'audible_until_ms = now_ms + 250', 'audible_until_ms = 0'),
            ('BK010', '("lk.agent.state", "listening")', '("lk.agent.state", "initializing")'),
            ('BK011', 'offers[j].job.agent_name == agent_name', 'true'),
            ('BK012', 'release_to_standby(mut d, idx, job)', 'reject(job)'),
            ('BK013', ' || d.conns[idx].sub_rtc.is_none()', ''),
            ('BK014', 'a=max-message-size:${MAX_DATA_MESSAGE}', 'a=max-message-size:262144'),
            ('BK014', '#define BK_DC_MAX_MSG 16384', '#define BK_DC_MAX_MSG 4096'),
            ('BK015', 'ssize_t n = send(s->tcp.fd', 'poll(0, 0, 2); ssize_t n = send(s->tcp.fd'),
            ('BK005', 'reply.visitor_sid != native_visitor_sid(d, reply.job.job.dispatch_id)', 'false'),
            ('BK005', 'if stale { .NotHeld } else', 'if false { .NotHeld } else'),
            ('BK005', 'if stale { .Some(.NotHeld) } else', 'if false { .Some(.NotHeld) } else'),
        ]
        source = (Path(__file__).resolve().parents[1] / "lint_native.py").read_text()
        self.assertEqual(set(re.findall(r"\bBK[0-9]{3}\b", source)), {case[0] for case in cases})
        for code, old, new in cases:
            with self.subTest(code=code, removed=old):
                changed = {p: text.replace(old, new) for p, text in self.sources.items()}
                self.assertNotEqual(changed, self.sources)
                # A comment or diagnostic string must not satisfy a guard.
                changed = {p: f'// {old}\nconst fake: str = "{old}"\n' + text for p, text in changed.items()}
                self.assertIn(code, {c for _, _, c, _ in lint(changed)})


if __name__ == '__main__':
    unittest.main()
