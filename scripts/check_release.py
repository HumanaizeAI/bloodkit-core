#!/usr/bin/env python3
"""Inspect a Git export without copying local state or logging matched text."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

# Exact file + rule + line digests. No file or directory is exempt.
# Reviewed examples cover test-only API secrets, the RFC 6455 WebSocket
# handshake and an expired token used to test an attribute decoder.
FIXTURES = {
    ("runtime/connection_limit_tests.blood", "generic-api-key",
     "b1a1a3aea1d8bcbf4a1117361f3e7218c5e9dcade66ff38334e70260689f0d29"),
    ("runtime/main.blood", "generic-api-key",
     "64bbdddd0c2250db17be9e60a8795fa599e3b4b13a16afd2a9db7e1aa4f51791"),
    ("runtime/native_demo_dispatch_tests.blood", "generic-api-key",
     "784d6af0c2aaac0cfca1b1bfd858302af2cafeddacb5275b34346c456b0a0762"),
    ("runtime/native_demo_dispatch_tests.blood", "generic-api-key",
     "be623a30d9676e330e496d204ee662c93c19d2dcd632b1b53565a01fd3fffae3"),
    ("runtime/recovery_retransmit_tests.blood", "generic-api-key",
     "1f0feb55d6526c46ebdd67829fc9557444030785545fef5fa9aede2de2e04e4d"),
    ("runtime/room_tests.blood", "jwt",
     "c920c25326d49e997b593dae47e1074b3af69e3ab6ac06f594c77340b938e72b"),
    ("runtime/tenant_policy_tests.blood", "generic-api-key",
     "464ca7643efe5b2271641b2da79ec4cf7f8c7ea1e964b7df755af0292b0f3437"),
    ("runtime/tenant_policy_tests.blood", "generic-api-key",
     "f72d7bad0042b92a1dbf507b8e6318135d6b64bed7c1aadc17d3181b8e7e52e3"),
}
# RFC 6455 section 4.2.2 fixes this public WebSocket handshake GUID.
WS_GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
SENSITIVE = re.compile(
    rb"/(?:Users|home)/[\w.-]+/"
    # At a path boundary, also catch standalone homes and names with spaces
    # or Unicode (escaped by json.dumps in benchmark output).
    rb"|(?<![\w.-])/(?:Users|home)/(?:[\w.\x80-\xff-]|\\u[0-9a-f]{4})"
    rb"|[a-z0-9-]+\.(?:railway\.app|railway\.internal)"
    rb"|\b[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}\b"
    rb"|\b[\w.+-]+@(?:gmail|googlemail|outlook|icloud)\.com\b",
    re.I,
)


def check(root, report):
    problems = set()
    for file in root.rglob("*"):
        name = file.relative_to(root).as_posix()
        if file.is_symlink() or file.name.startswith(".env") or file.suffix.lower() in {
            ".key", ".p12", ".pem", ".sqlite", ".db", ".log", ".kubeconfig"
        }:
            problems.add((name, "unexpected release file"))
        elif file.is_file() and SENSITIVE.search(file.read_bytes().replace(WS_GUID, b"")):
            problems.add((name, "possible private identifier"))
    proc = subprocess.run(
        ["gitleaks", "dir", "--no-banner", "--redact=100", "--report-format=json",
         "--report-path", str(report), "."], cwd=root, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL, check=False,
    )
    if proc.returncode not in (0, 1) or not report.is_file():
        raise RuntimeError("Gitleaks scan failed")
    rows = json.loads(report.read_text())
    if bool(proc.returncode) != bool(rows):
        raise RuntimeError("Inconsistent Gitleaks result")
    for row in rows:
        name, line, rule = row["File"], row["StartLine"], row["RuleID"]
        value = (root / name).read_bytes().splitlines()[line - 1]
        if line != row["EndLine"] or (name, rule, hashlib.sha256(value).hexdigest()) not in FIXTURES:
            problems.add((name, f"line {line} ({rule})"))
    for path, issue in sorted(problems):
        print(f"BKREL001 {path} {issue}", file=sys.stderr)
    if not problems:
        print(f"Release scan passed. {len(rows)} known synthetic matches.")
    return bool(problems)


if __name__ == "__main__":
    os.chdir(Path(__file__).resolve().parents[1])
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "export"
        root.mkdir()
        subprocess.run(["git", "checkout-index", "--all", "--prefix", str(root) + "/"], check=True)
        sys.exit(check(root, Path(tmp) / "report.json"))
