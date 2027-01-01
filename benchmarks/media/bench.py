#!/usr/bin/env python3
"""Compare two local RTC servers with the same two-peer Opus and data probe."""

import argparse
import hashlib
import http.client
import importlib.util
import json
import os
import platform
import resource
import secrets
import socket
import statistics
import subprocess
import tempfile
import time
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location(
    "control_bench", ROOT / "benchmarks/control/bench.py"
)
control = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(control)

# samples, warmup, pause between round trips in ms
WORKLOADS = {
    "voice": (60, 5, 100),  # mostly audio, near-equal wall time on both servers
    "data": (500, 20, 5),  # closed loop, so a slower server also takes longer
    "startup": (1, 1, 0),  # fresh joins, first audio and first data exchange
}
MIB = 1024 * 1024
TICK = 0.02


def usage_at(rows, when):
    return min(rows, key=lambda row: abs(row[0] - when))


def run_probe(command, env, pid, sample):
    """Run the probe to completion while sampling the server's counters."""
    rows = [(time.monotonic(), *sample(pid))]
    client_before = resource.getrusage(resource.RUSAGE_CHILDREN)
    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        probe = subprocess.Popen(
            command, env=env, stdin=subprocess.DEVNULL, stdout=out, stderr=err
        )
        deadline = time.monotonic() + 60
        try:
            while probe.poll() is None:
                if time.monotonic() > deadline:
                    raise RuntimeError("probe exceeded 60 s")
                time.sleep(TICK)
                rows.append((time.monotonic(), *sample(pid)))
        finally:
            if probe.poll() is None:
                probe.kill()
                probe.wait()
        out.seek(0)
        err.seek(0)
        stdout, stderr = out.read(), err.read().decode(errors="replace").strip()
    client_after = resource.getrusage(resource.RUSAGE_CHILDREN)
    client_cpu = sum(
        getattr(client_after, field) - getattr(client_before, field)
        for field in ("ru_utime", "ru_stime")
    )
    return probe.returncode, stdout, stderr, rows, client_cpu


def trial(binary, kind, probe, workload, red, sample, tcp_only=False):
    try:
        return _trial(binary, kind, probe, workload, red, sample, tcp_only)
    except (OSError, RuntimeError, subprocess.SubprocessError, http.client.HTTPException, ValueError):
        return {"valid": False, "error": "trial failed"}


def _trial(binary, kind, probe, workload, red, sample, tcp_only):
    samples, warmup, interval = WORKLOADS[workload]
    key, secret = "bench" + secrets.token_hex(8), secrets.token_hex(32)
    with tempfile.TemporaryDirectory(prefix="bk-media-") as scratch:
        config = Path(scratch) / "server.conf"
        # Keep the signaling port reserved while choosing a distinct RTC port.
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as http:
            http.bind((control.HOST, 0))
            port = http.getsockname()[1]
            tcp_port = control.free_port(socket.SOCK_STREAM) if tcp_only else 0
        control.write_config(config, kind, port, key, secret, tcp_port=tcp_port)
        env = {
            "PATH": os.defpath,
            "HOME": scratch,
            "TMPDIR": scratch,
            "GOMAXPROCS": "2",
        }
        server_env = env.copy()
        if tcp_only and kind == "native":
            server_env.update(
                BLOODKIT_TCP_LISTEN_PORT=str(tcp_port),
                BLOODKIT_TCP_PUBLIC_PORT=str(tcp_port),
                BLOODKIT_TCP_PUBLIC_IP=control.HOST,
            )
        sandbox = [control.SANDBOX, "-p", control.PROFILE]
        server = subprocess.Popen(
            [*sandbox, str(binary), "--config", str(config)],
            cwd=scratch,
            env=server_env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            control.wait_ready(server, port)
            time.sleep(0.2)
            idle_start, idle_cpu = time.monotonic(), sample(server.pid)[0]
            time.sleep(1)
            cpu, rss_idle = sample(server.pid)
            idle = (cpu - idle_cpu) / 1e6 / (time.monotonic() - idle_start)
            code, stdout, _, rows, client_cpu = run_probe(
                [
                    *sandbox,
                    str(probe),
                    *(["--expect-tcp-port", str(tcp_port)] if tcp_only else []),
                    *(["--red"] if red else []),
                    *("--url", f"ws://127.0.0.1:{port}", "--samples", str(samples)),
                    *("--warmup", str(warmup), "--interval", f"{interval}ms"),
                ],
                env | {"LIVEKIT_API_KEY": key, "LIVEKIT_API_SECRET": secret},
                server.pid,
                sample,
            )
            if server.poll() is not None:
                return {"valid": False, "error": f"server exited ({server.returncode})"}
            if code:
                try:
                    alive = control.exchange(port, "GET", "/")[0] == 200
                except OSError:
                    alive = False
                return {"valid": False, "error": "probe failed", "server_healthy": alive}
        finally:
            server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()

    try:
        report = json.loads(stdout)
        rtt, cancel = report["data_rtt"], report["cancel"]
        total = report["audio_packets_received"]
        during = report["audio_packets_during_samples"]
        frame_ms = report["audio_frame_duration_ms"]
        counts = (report["schema_version"], report["gomaxprocs"], rtt["samples"],
                  rtt["warmup_samples"], cancel["stale_acks_ignored"])
        times = (report["publisher_join_ms"], report["subscriber_join_ms"],
                 report["publish_to_first_audio_rtp_ms"], cancel["ack_rtt_ms"],
                 rtt["p50_ms"], rtt["p95_ms"], rtt["interval_ms"], frame_ms)
    except (KeyError, TypeError, ValueError, RecursionError):
        return {"valid": False, "error": "invalid probe report"}
    if (
        any(type(n) is not int for n in (*counts, total, during))
        or counts != (1, 2, samples, warmup, 1)
        or any(type(t) not in (int, float) or not 0 <= t <= 60_000 for t in times)
        or rtt["p50_ms"] > rtt["p95_ms"]
        or rtt["interval_ms"] != interval or frame_ms != 20
        or not 0 <= during < total < 2**64  # first packet precedes warmup
    ):
        return {"valid": False, "error": "invalid probe report"}
    # Require 80% of the 20 ms frames due over scheduled pauses alone.
    # The final sample has no pause. Startup has no scheduled pauses.
    window_ms = (samples - 1) * interval
    if during * frame_ms < 0.8 * window_ms or total * frame_ms < 0.8 * (window_ms + warmup * interval):
        return {"valid": False, "error": "insufficient audio"}
    result = {
        "valid": True,
        "publisher_join_ms": report["publisher_join_ms"],
        "subscriber_join_ms": report["subscriber_join_ms"],
        "first_audio_ms": report["publish_to_first_audio_rtp_ms"],
        # Add within a trial. The median of a sum need not be the sum of medians.
        "join_and_publish_ms": (report["publisher_join_ms"] + report["subscriber_join_ms"]
                                + report["publish_to_first_audio_rtp_ms"]),
        "data_p50_ms": rtt["p50_ms"],
        "data_p95_ms": rtt["p95_ms"],
        "server_idle_cpu_ms_per_s": idle,
        "server_session_cpu_ms": (rows[-1][1] - rows[0][1]) / 1e6,
        "session_wall_s": rows[-1][0] - rows[0][0],
        "client_cpu_ms": client_cpu * 1e3,
        "rss_idle_mib": rss_idle / MIB,
        "rss_max_sample_mib": max(row[2] for row in rows) / MIB,
    }
    if workload != "startup":
        try:
            audio = report["audio_playback"]
            p50, p95, p99 = (audio[f"transit_p{p}_ms"] for p in (50, 95, 99))
            gap95, silence = audio["gap_percentiles_ms"]["p95"], audio["max_silence_ms"]
            matched, gaps, late = audio["transit_samples"], audio["gaps"], audio["gaps_over_40_ms"]
        except (KeyError, TypeError):
            return {"valid": False, "error": "missing audio measurements"}
        if (any(type(n) is not int for n in (matched, gaps, late))
                or matched != during or gaps != during - 1 or not 0 <= late <= gaps
                or any(type(t) not in (int, float) or not 0 <= t <= 60_000
                       for t in (p50, p95, p99, gap95, silence))
                or not 0 <= p50 <= p95 <= p99 or gap95 > silence):
            return {"valid": False, "error": "incomplete audio measurements"}
        result.update(audio_transit_p50_ms=p50, audio_transit_p95_ms=p95, audio_transit_p99_ms=p99,
                      arrival_gap_p95_ms=gap95, max_silence_ms=silence, gaps_over_40_ms=late)
        # The measured phase ends just before exit. This length is a low estimate
        # because the mean round trip exceeds p50. Take the last 80% of it, ending
        # 100 ms early, to leave out the joins and the teardown.
        phase = samples * (interval + rtt["p50_ms"]) / 1e3
        end = usage_at(rows, rows[-1][0] - 0.1)
        begin = usage_at(rows, end[0] - 0.8 * phase)
        if end[0] <= begin[0]:
            return {"valid": False, "error": "insufficient CPU samples"}
        result["server_steady_cpu_ms_per_s"] = (
            (end[1] - begin[1]) / 1e6 / (end[0] - begin[0])
        )
        result["audio_packets_during_samples"] = during
    return {k: round(v, 3) if isinstance(v, float) else v for k, v in result.items()}


def summarize(trials):
    valid = [t for t in trials if t["valid"]]
    metrics = [k for k in valid[0] if k != "valid"] if valid else []
    return {
        "attempts": len(trials),
        "passed": len(valid),
        "errors": dict(Counter(t["error"] for t in trials if not t["valid"])),
        "metrics": {
            name: {
                "median": round(statistics.median(t[name] for t in valid), 3),
                "min": min(t[name] for t in valid),
                "max": max(t[name] for t in valid),
            }
            for name in metrics
        },
    }


def main():
    dist = ROOT / "dist"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--livekit", type=Path, default=dist / "livekit-server")
    parser.add_argument("--native", type=Path, default=ROOT / "dist/bloodkit-host")
    parser.add_argument("--probe", type=Path, help="default: dist/probe, or dist/probe-tcp with --tcp-only")
    parser.add_argument("--workload", choices=WORKLOADS, default="voice")
    parser.add_argument("--tcp-only", action="store_true", help="require shared ICE-TCP on both servers")
    parser.add_argument("--red", action="store_true", help="publish RED, receive Opus")
    parser.add_argument(
        "--trials",
        type=int,
        choices=range(1, 51),
        metavar="1..50",
        default=5,
        help="attempts per server, failures included",
    )
    args = parser.parse_args()
    args.probe = args.probe or dist / ("probe-tcp" if args.tcp_only else "probe")
    if platform.system() != "Darwin" or not os.access(control.SANDBOX, os.X_OK):
        parser.error("macOS and sandbox-exec are required for loopback isolation")
    binaries = {
        name: getattr(args, name).resolve() for name in ("livekit", "native", "probe")
    }
    artifacts = {}
    for name, binary in binaries.items():
        if not binary.is_file() or not os.access(binary, os.X_OK):
            parser.error(f"missing executable: {binary}")
        with binary.open("rb") as executable:
            digest = hashlib.file_digest(executable, "sha256").hexdigest()
        artifacts[name] = {"path": str(binary), "sha256": digest}

    sample = control.usage_sampler()
    load_start = os.getloadavg()[0]
    trials = {"livekit": [], "native": []}
    for i in range(args.trials):
        for name in ("livekit", "native") if i % 2 == 0 else ("native", "livekit"):
            trials[name].append(
                trial(
                    binaries[name],
                    name,
                    binaries["probe"],
                    args.workload,
                    args.red,
                    sample,
                    args.tcp_only,
                )
            )
    summary = {name: summarize(rows) for name, rows in trials.items()}
    print(
        json.dumps(
            {
                "workload": args.workload,
                "tcp_only": args.tcp_only,
                "red": args.red,
                "platform": platform.platform(),
                "logical_cpus": os.cpu_count(),
                "load_1m": [round(load_start, 2), round(os.getloadavg()[0], 2)],
                "artifacts": artifacts,
                "trials": trials,
                "summary": summary,
            },
            indent=2,
        )
    )
    return any(s["passed"] != s["attempts"] for s in summary.values())


if __name__ == "__main__":
    raise SystemExit(main())
