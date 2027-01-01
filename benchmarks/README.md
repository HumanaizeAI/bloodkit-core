# BloodKit Core and LiveKit Server

**December 31, 2026 · local loopback · experimental alpha.** We ran the same clients against a release build of BloodKit Core and the stock Homebrew build of [LiveKit Server 1.14.1](https://github.com/livekit/livekit/releases/tag/v1.14.1) on a 12-logical-CPU arm64 Mac running macOS 27.2.1. Each server had the machine to itself relative to the other server, with ordinary background load. Results include all attempts.

[Per-trial measurements, executable hashes and byte counts](results.json) · [Host setup](../runtime/README.md)

**What matters for choosing a server** — BloodKit used less memory and handled the small room API workload with less CPU time. Its median publisher and subscriber joins took longer, and its idle CPU use was higher. The difference in steady call CPU time was small compared with the spread across trials. This test covers one call at a time. It does not establish production capacity, reliability, infrastructure cost savings or performance at scale.

## Reproduce

Use macOS with Python 3.11+, `sandbox-exec`, Go 1.26 and the native dependencies in the [host guide](../runtime/README.md). Run from the root. Supply the path to a trusted LiveKit binary. Check its version before comparing results.

```sh
python3 scripts/update_pstack.py fetch --dest .pstack/plugin
scripts/ci-linux-runtime.sh
(cd benchmarks/probe && go mod verify && go test ./... && go build -trimpath -o ../../dist/probe .)
LK="$(command -v livekit-server)"
"$LK" --version
python3 benchmarks/control/bench.py --livekit "$LK" --cycles 100 --trials 5 > dist/control.json
python3 benchmarks/media/bench.py --livekit "$LK" --workload voice --trials 7 > dist/voice.json
python3 benchmarks/media/bench.py --livekit "$LK" --workload startup --red --trials 3 > dist/red.json
(cd benchmarks/probe && ./go-tcp.sh test ./... && ./go-tcp.sh build -trimpath -o ../../dist/probe-tcp .)
python3 benchmarks/media/bench.py --livekit "$LK" --tcp-only --workload voice --trials 7 > dist/tcp.json
```

These scripts start fresh processes with temporary credentials and restrict the server and media client to loopback. A failed trial makes the command exit unsuccessfully. Raw output may include local paths and diagnostic text. The published JSON retains numeric measurements, counts and hashes only. The Go probe is a separate client and is never linked into the server. `--tcp-only` needs its own probe build because the SDK does not expose ICE-TCP. `go-tcp.sh` enables it in a temporary SDK copy. Both servers use the same probe. It checks all four connections against the expected loopback TCP port.

## Voice and reliable data

Each peer joins the same new room. The publisher sends synthetic Opus frames every 20 ms. The receiver checks audio and echoes data messages. After five warmups, the probe makes 60 measured reliable round trips with a 100 ms pause between them and checks that a stale acknowledgement after cancellation is ignored. Each trial uses new processes. Server order alternates. The Go server and probe use `GOMAXPROCS=2` for this workload. The one-minute system load averages at the beginning and end were 5.66 and 5.18.

RSS means resident set size. Sampling the process about every 20 ms can miss brief peaks. Idle CPU covers one second. The steady CPU estimate uses a window in the measured phase, excluding joins and shutdown. CPU time is process time, so 10 ms per second corresponds to about 1% of one core. The audio metric measures publish to first RTP packet, excluding joins and acoustic playback. Data latency measures application round trips. Speech synthesis, model response time and public network delay are outside the measurement.

Both servers completed 7/7 calls. Cells show median (minimum–maximum) across trials.

| Metric | LiveKit 1.14.1 | BloodKit Core |
|---|---:|---:|
| Idle RSS, MiB | 44.484 (43.969–45.484) | 8.297 (8.234–8.406) |
| Largest sampled RSS, MiB | 56.297 (55.156–56.547) | 16.078 (16.016–16.219) |
| Idle CPU, ms/s | 0.100 (0.056–0.254) | 4.257 (3.008–9.441) |
| Steady call CPU, ms/s | 14.710 (12.933–35.624) | 14.019 (9.964–18.612) |
| Server CPU for session, ms | 133.236 (102.573–251.563) | 123.582 (80.585–156.530) |
| Session wall time, s | 6.749 (6.723–7.277) | 7.760 (7.114–7.870) |
| Publisher join, ms | 16.812 (15.774–19.941) | 114.076 (63.324–163.745) |
| Subscriber join, ms | 11.639 (11.278–13.131) | 112.378 (62.024–163.244) |
| First audio, ms | 180.984 (180.645–182.065) | 362.026 (43.458–903.023) |
| Data RTT p50, ms | 0.602 (0.566–1.692) | 3.723 (3.399–3.917) |
| Data RTT p95, ms | 1.518 (0.997–2.308) | 4.943 (4.426–5.266) |
| Client CPU, ms | 171.378 (123.518–296.301) | 188.439 (119.844–221.079) |

The RED startup check sends redundant audio and verifies receipt of Opus. Both servers completed 3/3 trials with a single measured data exchange after one warmup. Those startup runs are separate from the voice medians.

## Room control

Each server handled 2,000/2,000 timed HTTP requests. One cycle creates a room, lists it, deletes it and verifies it is absent. Each of five trials included five warmup cycles followed by 100 timed cycles with four requests each. The runner checks authentication rejection and requested room limits before timing. LiveKit runs first in each pair. Latency covers the loopback HTTP exchange, excluding response validation. Per-trial percentiles use nearest rank. The table reports the median and range of those per-trial values. CPU covers the entire batch of 400 timed operations, with RSS sampled before, during and after it.

| Metric | LiveKit 1.14.1 | BloodKit Core |
|---|---:|---:|
| Server CPU, ms | 102.213 (98.761–104.986) | 9.981 (9.053–10.799) |
| Elapsed time, ms | 97.703 (94.905–103.384) | 51.732 (45.931–54.349) |
| Warm RSS, MiB | 49.016 (48.688–49.469) | 8.266 (8.219–8.453) |
| Largest sampled RSS, MiB | 58.453 (58.328–59.781) | 8.297 (8.266–8.469) |
| Request p50, ms | 0.231 (0.215–0.234) | 0.117 (0.102–0.123) |
| Request p95, ms | 0.351 (0.334–0.365) | 0.151 (0.149–0.168) |

## Launch film

The [original 24-second film, updated with the public link](https://github.com/HumanaizeAI/bloodkit-core/releases/download/v0.1.0-alpha.1/BloodKit-Core.mp4) records an earlier experiment against a locally modified Go baseline. It used different builds and client logic. Read these figures as the historical record of the film. For a comparison with the stock release, use the tables above.

| Figure in the film | Earlier Go baseline | Earlier BloodKit |
|---|---:|---:|
| Voice idle RSS | 39.9 MiB | 8.2 MiB |
| Largest sampled voice RSS | 51.9 MiB | 16.0 MiB |
| Room API CPU per 400 requests | 93.74 ms | 7.43 ms |
| Room API warm RSS | 45.13 MiB | 7.52 MiB |
| Room API p50 | 202 µs | 92 µs |
| Room API p95 | 313 µs | 117 µs |

The 92% CPU figure in the film is specific to room API calls. It should never be used to estimate the cost of a voice session.
