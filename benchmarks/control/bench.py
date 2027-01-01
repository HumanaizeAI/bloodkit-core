#!/usr/bin/env python3
"""Run a bounded macOS loopback comparison of two local RoomService executables."""

import argparse
import base64
import ctypes
import hashlib
import hmac
import http.client
import json
import math
import os
import platform
import secrets
import signal
import socket
import statistics
import subprocess
import tempfile
import time
from collections import Counter
from pathlib import Path

HOST = "127.0.0.1"
SANDBOX = "/usr/bin/sandbox-exec"
PROFILE = """
(version 1)
(allow default)
(deny network*)
(allow network-bind (local ip "localhost:*"))
(allow network-inbound (local ip "localhost:*"))
(allow network-outbound (remote ip "localhost:*"))
"""
ROOM_FIELDS = {"empty_timeout": 60, "departure_timeout": 20, "max_participants": 2}
TIMEOUT = 0.5
WARMUP = 5
MIB = 1024 * 1024


class ProcessUsage(ctypes.Structure):
    # Darwin <sys/resource.h>, RUSAGE_INFO_V0. CPU fields use Mach time units.
    _fields_ = [
        ("uuid", ctypes.c_uint8 * 16),
        ("user_ticks", ctypes.c_uint64),
        ("system_ticks", ctypes.c_uint64),
        ("package_idle_wakeups", ctypes.c_uint64),
        ("interrupt_wakeups", ctypes.c_uint64),
        ("pageins", ctypes.c_uint64),
        ("wired_bytes", ctypes.c_uint64),
        ("rss_bytes", ctypes.c_uint64),
        ("physical_footprint", ctypes.c_uint64),
        ("start_abstime", ctypes.c_uint64),
        ("exit_abstime", ctypes.c_uint64),
    ]


def usage_sampler():
    sample = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True).proc_pid_rusage
    sample.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.POINTER(ProcessUsage)]
    sample.restype = ctypes.c_int
    timebase = (ctypes.c_uint32 * 2)()
    mach_timebase_info = ctypes.CDLL("/usr/lib/libSystem.B.dylib").mach_timebase_info
    mach_timebase_info.argtypes = [ctypes.POINTER(ctypes.c_uint32)]
    mach_timebase_info.restype = ctypes.c_int
    if mach_timebase_info(timebase) != 0 or not timebase[1]:
        raise RuntimeError("could not determine the Mach timebase")
    ns_per_tick = timebase[0] / timebase[1]

    def usage(pid):
        counters = ProcessUsage()
        if sample(pid, 0, ctypes.byref(counters)) != 0:
            errno = ctypes.get_errno()
            raise OSError(errno, os.strerror(errno))
        return (
            counters.user_ticks + counters.system_ticks
        ) * ns_per_tick, counters.rss_bytes

    return usage


def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def bearer_token(key, secret):
    def base64url(data):
        return base64.urlsafe_b64encode(data).rstrip(b"=")

    now = int(time.time())
    claims = {
        "iss": key,
        "sub": "benchmark",
        "nbf": now - 5,
        "exp": now + 300,
        "video": {"roomCreate": True, "roomList": True},
    }
    parts = b".".join(
        base64url(json.dumps(value, separators=(",", ":")).encode())
        for value in ({"alg": "HS256", "typ": "JWT"}, claims)
    )
    signature = hmac.digest(secret.encode(), parts, "sha256")
    return "Bearer " + b".".join((parts, base64url(signature))).decode()


def write_config(path, server, port, key, secret, *, tcp_port=0):
    if server == "livekit":
        udp = 0 if tcp_port else free_port(socket.SOCK_DGRAM)
        force_tcp = "\n  force_tcp: true" if tcp_port else ""
        config = f"""port: {port}
bind_addresses: [{HOST}]
logging:
  level: error
rtc:
  node_ip: {HOST}
  use_external_ip: false
  enable_loopback_candidate: true
  tcp_port: {tcp_port}{force_tcp}
  udp_port: {udp}
  ips:
    includes: [{HOST}/32]
  stun_servers: [{HOST}:{tcp_port or udp}]
keys:
  {key}: "{secret}"
"""
    else:
        config = json.dumps(
            {
                "bind_host": HOST,
                "http_port": port,
                "node_ip": HOST,
                "tenants": [
                    {
                        "tenant_id": "benchmark",
                        "api_key": key,
                        "api_secret": secret,
                        "agent_name": "unused",
                        "max_rooms": 4,
                    }
                ],
                "metrics_user": "benchmark",
                "metrics_pass": secrets.token_hex(32),
            }
        )
    with os.fdopen(
        os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), "w"
    ) as out:
        out.write(config)


def exchange(port, method, route, data=None, auth=None):
    connection = http.client.HTTPConnection(HOST, port, timeout=TIMEOUT)
    headers = {"Connection": "close"}
    if data is not None:
        headers["Content-Type"] = "application/json"
    if auth:
        headers["Authorization"] = auth
    try:
        connection.request(method, route, data, headers)
        with connection.getresponse() as response:
            body = response.read((1 << 20) + 1)
            if len(body) > 1 << 20:
                raise ValueError("response exceeds 1 MiB")
            return response.status, response.getheader("Content-Type", ""), body
    finally:
        connection.close()


def wait_ready(process, port):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"server exited during startup ({process.returncode})")
        try:
            status, _, body = exchange(port, "GET", "/")
            if status == 200 and body.strip() == b"OK":
                return
        except (OSError, http.client.HTTPException):
            pass
        time.sleep(0.02)
    raise RuntimeError("server readiness timed out")


def room_request(port, rpc, request, expected, auth, status_expected=200):
    data = json.dumps(request, separators=(",", ":")).encode()
    start = time.perf_counter_ns()
    try:
        status, content_type, raw = exchange(
            port, "POST", "/twirp/livekit.RoomService/" + rpc, data, auth
        )
        elapsed_ms = (time.perf_counter_ns() - start) / 1e6
        if status != status_expected:
            return elapsed_ms, f"HTTP {status}, expected {status_expected}"
        if content_type.split(";", 1)[0].strip().lower() != "application/json":
            return elapsed_ms, "response content type differs"
        body = json.loads(raw)
        if not isinstance(body, dict) or not expected(body):
            return elapsed_ms, "response JSON differs from expected room state"
        return elapsed_ms, None
    except (OSError, http.client.HTTPException, ValueError, RecursionError) as error:
        return None, type(error).__name__


def has_rooms(body, names):
    rooms = body.get("rooms", [])
    return (
        isinstance(rooms, list)
        and all(isinstance(room, dict) for room in rooms)
        and [room.get("name") for room in rooms] == names
    )


def cycle(port, name, auth, limits=ROOM_FIELDS):
    fields = {"name": name, **limits}
    steps = (
        (
            "CreateRoom",
            "CreateRoom",
            fields,
            lambda body: all(body.get(k) == v for k, v in fields.items()),
        ),
        ("ListRooms.present", "ListRooms", {}, lambda body: has_rooms(body, [name])),
        ("DeleteRoom", "DeleteRoom", {"room": name}, lambda body: body == {}),
        ("ListRooms.absent", "ListRooms", {}, lambda body: has_rooms(body, [])),
    )
    for label, rpc, request, expected in steps:
        elapsed, error = room_request(port, rpc, request, expected, auth)
        yield label, elapsed, error


def measure(process, port, auth, cycles, sample):
    wait_ready(process, port)
    _, error = room_request(
        port,
        "ListRooms",
        {},
        lambda body: body.get("code") == "unauthenticated",
        auth=None,
        status_expected=401,
    )
    if error:
        raise RuntimeError(f"unauthenticated ListRooms check failed: {error}")

    # A host ignoring the supplied limits could still echo all the default values.
    nondefault = {"empty_timeout": 37, "departure_timeout": 11, "max_participants": 1}
    for i in range(WARMUP):
        limits = nondefault if i == 0 else ROOM_FIELDS
        for label, _, error in cycle(port, f"warmup-{i}", auth, limits):
            if error:
                raise RuntimeError(f"warmup {label} failed: {error}")

    errors = Counter()
    latencies = []
    attempts = 0
    cpu_start, rss_start = sample(process.pid)
    peak_rss = rss_start
    start = time.monotonic()
    for i in range(cycles):
        for label, elapsed, error in cycle(port, f"bench-{i}", auth):
            attempts += 1
            if error:
                errors[f"{label}: {error}"] += 1
            else:
                latencies.append(elapsed)
            if time.monotonic() - start >= 8:
                errors["measurement deadline exceeded"] += 1
                break
        if time.monotonic() - start >= 8:
            break
        if (i + 1) % 10 == 0:
            peak_rss = max(peak_rss, sample(process.pid)[1])
    cpu_end, rss_end = sample(process.pid)
    valid = len(latencies) == cycles * 4 and not errors
    return {
        "valid": valid,
        "planned": cycles * 4,
        "attempted": attempts,
        "correct": len(latencies),
        "failures": attempts - len(latencies),
        "errors": dict(errors),
        "cpu_ms": round((cpu_end - cpu_start) / 1e6, 3) if valid else None,
        "wall_ms": round((time.monotonic() - start) * 1e3, 3) if valid else None,
        "rss_start_mib": round(rss_start / MIB, 3) if valid else None,
        "rss_max_sample_mib": round(max(peak_rss, rss_end) / MIB, 3) if valid else None,
        "p50_ms": round(statistics.median(latencies), 3) if valid else None,
        "p95_ms": round(sorted(latencies)[math.ceil(len(latencies) * 0.95) - 1], 3)
        if valid
        else None,
    }


def run(binary, server, cycles, sample, key, secret, auth):
    with tempfile.TemporaryDirectory(prefix="bk-control-") as scratch:
        config = Path(scratch) / (
            "livekit.yaml" if server == "livekit" else "native.json"
        )
        port = free_port(socket.SOCK_STREAM)
        write_config(config, server, port, key, secret)
        flags = ["--config", str(config)]
        process = subprocess.Popen(
            [SANDBOX, "-p", PROFILE, str(binary), *flags],
            cwd=scratch,
            env={"PATH": os.defpath, "HOME": scratch, "TMPDIR": scratch},
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            signal.setitimer(signal.ITIMER_REAL, 15)
            return measure(process, port, auth, cycles, sample)
        finally:
            signal.setitimer(signal.ITIMER_REAL, 0)
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def summarize(trials):
    summary = {}
    for metric in (
        "cpu_ms",
        "wall_ms",
        "rss_start_mib",
        "rss_max_sample_mib",
        "p50_ms",
        "p95_ms",
    ):
        values = [trial[metric] for trial in trials]
        summary[metric] = {
            "median": statistics.median(values),
            "min": min(values),
            "max": max(values),
        }
    return summary


def main():
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--livekit",
        type=Path,
        default=root / "dist/livekit-server",
    )
    parser.add_argument("--native", type=Path, default=root / "dist/bloodkit-host")
    parser.add_argument(
        "--cycles", type=int, choices=range(1, 501), metavar="1..500", default=100
    )
    parser.add_argument("--trials", type=int, choices=range(1, 6), default=5)
    args = parser.parse_args()
    if platform.system() != "Darwin" or not os.access(SANDBOX, os.X_OK):
        parser.error("macOS and sandbox-exec are required for loopback isolation")
    binaries = {"livekit": args.livekit.resolve(), "native": args.native.resolve()}
    if len(set(binaries.values())) != 2:
        parser.error("supply two different binaries")
    for binary in binaries.values():
        if not binary.is_file() or not os.access(binary, os.X_OK):
            parser.error(f"missing executable: {binary}")
    artifacts = {}
    for name, binary in binaries.items():
        with binary.open("rb") as executable:
            artifacts[name] = {
                "path": str(binary),
                "sha256": hashlib.file_digest(executable, "sha256").hexdigest(),
            }
    if artifacts["livekit"]["sha256"] == artifacts["native"]["sha256"]:
        parser.error("the two executables have identical contents")

    sample = usage_sampler()
    key, secret = "bench" + secrets.token_hex(8), secrets.token_hex(32)
    auth = bearer_token(key, secret)
    trials = {name: [] for name in binaries}
    for i in range(args.trials):
        # Alternate first position, as in the two-peer benchmark.
        for name in ("livekit", "native") if i % 2 == 0 else ("native", "livekit"):
            binary = binaries[name]
            try:
                result = run(binary, name, args.cycles, sample, key, secret, auth)
            except (OSError, RuntimeError) as error:
                result = {"valid": False, "run_error": str(error)}
            trials[name].append(result)

    comparable = all(trial["valid"] for side in trials.values() for trial in side)
    print(
        json.dumps(
            {
                "machine": {"os": platform.platform(), "logical_cpus": os.cpu_count()},
                "artifacts": artifacts,
                "cycles_per_trial": args.cycles,
                "warmup_cycles_per_trial": WARMUP,
                "comparable": comparable,
                "trials": trials,
                "summary": {name: summarize(rows) for name, rows in trials.items()}
                if comparable
                else None,
            },
            indent=2,
        )
    )
    return 0 if comparable else 1


def on_terminate(signum, _frame):
    raise SystemExit(128 + signum)


def on_deadline(_signum, _frame):
    raise RuntimeError("trial exceeded the 15 second deadline")


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, on_terminate)
    signal.signal(signal.SIGALRM, on_deadline)
    raise SystemExit(main())
