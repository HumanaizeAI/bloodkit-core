# BloodKit Core and LiveKit Server

**January 1, 2027 UTC · experimental alpha · synthetic loopback.** We tested BloodKit Core at `45bb9a9` against stock [LiveKit Server 1.14.1](https://github.com/livekit/livekit/releases/tag/v1.14.1). The tests use one two-person call at a time on a 12-logical-CPU arm64 Mac running macOS 27.2.1. Processes start fresh. The two servers alternate first position in each batch. Other applications share the machine.

[All attempts and binary hashes](transport.json) · [Earlier alpha measurements](results.json) · [Host setup](../runtime/README.md)

## Reading the results

Each cell shows the median and full range across calls. The last column counts how often BloodKit measured lower in the same round. Each p95 comes from the samples in one call. A median below a target can hide individual calls above it.

- **Startup** adds two sequential joins and the interval from publishing to the first received RTP packet in each call. The subscriber receives synthetic Opus frames at 20 ms intervals. The test ends before jitter buffering or speaker playback.
- **Audio transit** uses the same process clock at the sender's RTP write and receiver's RTP read. We match the timestamp and sequence number of each received packet in the window. Timing includes client and server work. Missing audio, unmatched samples and bad message ordering can fail a call.
- **Messaging** measures a reliable request and its acknowledgement. The sustained workload uses 20 warmups and 500 round trips with 5 ms pauses. Voice uses five warmups and 60 round trips with 100 ms pauses. Each call checks cancellation and stale replies.
- **Transport** uses the same client for both servers in each pair. The TCP build enables IPv4 TCP candidates in a temporary SDK copy and checks all four selected connections against the expected port. The standard client uses UDP.
- **Resources** cover the server process. We sample RSS about every 20 ms, so short spikes may be missed. A CPU reading of 10 ms/s is 1% of a core. Idle CPU uses one second before the call. A zero can mean below measurement resolution.

These short runs leave capacity, network loss, internet latency, call quality and hosting bills unmeasured. Shared machine load affects both servers. Reproduce on your hardware before drawing conclusions.

## Sustained TCP messaging

Both servers completed all 8 calls. System load average (one minute) started at 3.05 and ended at 11.62.

Message p95 fell below 0.99 ms in 5/8 BloodKit calls and 5/8 LiveKit calls. The receiver recorded 6 gaps over 40 ms on BloodKit and 2 on LiveKit. Gaps include client scheduling delays.

| Metric | BloodKit Core | LiveKit 1.14.1 | BloodKit lower |
|---|---:|---:|---:|
| Both joins plus first audio (ms) | 471.371 (446.540–477.033) | 2,074.934 (2,070.379–2,100.917) | 8/8 |
| Publish to first audio (ms) | 41.802 (21.222–42.378) | 42.270 (41.669–42.887) | 6/8 |
| Reliable message RTT p50 (ms) | 0.438 (0.295–0.576) | 0.494 (0.259–0.684) | 6/8 |
| Reliable message RTT p95 (ms) | 0.940 (0.576–8.022) | 0.976 (0.793–6.856) | 4/8 |
| Audio transit p50 (ms) | 0.163 (0.120–0.233) | 0.176 (0.112–0.264) | 6/8 |
| Audio transit p95 (ms) | 0.401 (0.247–15.299) | 0.493 (0.272–4.618) | 3/8 |
| Audio transit p99 (ms) | 1.559 (0.711–26.771) | 1.217 (0.347–12.999) | 3/8 |
| Largest silence (ms) | 28.526 (21.477–69.810) | 24.219 (20.681–50.144) | 2/8 |
| Steady server CPU (ms/s) | 47.456 (32.746–61.236) | 78.213 (44.088–90.397) | 7/8 |
| Idle server CPU (ms/s) | 0.000 (0.000–0.000) | 0.099 (0.054–0.260) | 8/8 |
| Idle RSS (MiB) | 7.914 (7.828–8.031) | 44.469 (43.359–45.594) | 8/8 |
| Peak sampled RSS (MiB) | 18.148 (18.031–18.219) | 58.617 (58.219–60.078) | 8/8 |

## TCP voice

Both servers completed all 7 calls. System load average (one minute) started at 11.62 and ended at 5.62.

Message p95 fell below 0.99 ms in 1/7 BloodKit calls and 0/7 LiveKit calls. The receiver recorded 0 gaps over 40 ms on BloodKit and 1 on LiveKit. Gaps include client scheduling delays.

| Metric | BloodKit Core | LiveKit 1.14.1 | BloodKit lower |
|---|---:|---:|---:|
| Both joins plus first audio (ms) | 469.552 (450.358–471.882) | 2,072.743 (2,070.498–2,076.591) | 7/7 |
| Publish to first audio (ms) | 41.903 (21.540–42.820) | 42.463 (42.074–43.523) | 6/7 |
| Reliable message RTT p50 (ms) | 0.902 (0.342–1.106) | 0.984 (0.593–1.206) | 4/7 |
| Reliable message RTT p95 (ms) | 1.427 (0.497–2.560) | 2.000 (1.714–6.292) | 6/7 |
| Audio transit p50 (ms) | 0.320 (0.131–0.397) | 0.331 (0.191–0.433) | 4/7 |
| Audio transit p95 (ms) | 0.489 (0.222–0.715) | 0.770 (0.669–3.337) | 7/7 |
| Audio transit p99 (ms) | 0.653 (0.460–0.943) | 1.250 (0.760–5.934) | 7/7 |
| Largest silence (ms) | 21.799 (21.287–24.851) | 26.761 (21.554–47.543) | 6/7 |
| Steady server CPU (ms/s) | 29.712 (10.046–31.768) | 25.510 (15.813–31.317) | 3/7 |
| Idle server CPU (ms/s) | 0.000 (0.000–0.000) | 0.214 (0.074–0.487) | 7/7 |
| Idle RSS (MiB) | 7.938 (7.844–7.969) | 43.766 (42.703–44.438) | 7/7 |
| Peak sampled RSS (MiB) | 16.250 (16.094–16.406) | 56.266 (55.703–56.703) | 7/7 |

### TCP voice repeat

Both servers completed five more calls with the same binaries. The one-minute load average went from 6.34 to 8.95. The medians below are for this repeat alone. See `voice_repeat` in [the raw data](transport.json).

| Median per call | BloodKit Core | LiveKit 1.14.1 |
|---|---:|---:|
| Both joins plus first audio (ms) | 467.634 | 2,077.685 |
| Publish to first audio (ms) | 41.614 | 42.931 |
| Audio transit p95 (ms) | 0.546 | 0.908 |
| Reliable message round trip p95 (ms) | 1.639 | 2.401 |
| Steady server CPU (ms/s) | 22.521 | 14.564 |

Across both voice series only 3 of 12 BloodKit calls kept message p95 below 0.99 ms. The startup advantage held, and CPU use remained higher.

## Sustained UDP messaging

Both servers completed all 7 calls. System load average (one minute) started at 5.62 and ended at 6.14.

Message p95 fell below 0.99 ms in 3/7 BloodKit calls and 1/7 LiveKit calls. The receiver recorded 0 gaps over 40 ms on BloodKit and 0 on LiveKit. Gaps include client scheduling delays.

| Metric | BloodKit Core | LiveKit 1.14.1 | BloodKit lower |
|---|---:|---:|---:|
| Both joins plus first audio (ms) | 68.299 (67.462–120.584) | 210.001 (207.671–211.909) | 7/7 |
| Publish to first audio (ms) | 41.657 (41.544–42.108) | 180.972 (180.702–181.770) | 7/7 |
| Reliable message RTT p50 (ms) | 0.395 (0.294–0.772) | 0.363 (0.309–0.479) | 4/7 |
| Reliable message RTT p95 (ms) | 1.087 (0.387–5.306) | 1.160 (0.943–1.210) | 5/7 |
| Audio transit p50 (ms) | 0.173 (0.134–0.296) | 0.160 (0.135–0.206) | 4/7 |
| Audio transit p95 (ms) | 0.433 (0.172–4.977) | 0.489 (0.428–0.892) | 4/7 |
| Audio transit p99 (ms) | 0.707 (0.252–10.980) | 0.783 (0.579–3.229) | 5/7 |
| Largest silence (ms) | 20.951 (20.603–31.737) | 22.758 (20.672–29.384) | 5/7 |
| Steady server CPU (ms/s) | 38.118 (25.305–78.657) | 57.177 (40.696–79.564) | 5/7 |
| Idle server CPU (ms/s) | 0.000 (0.000–0.000) | 0.135 (0.046–0.217) | 7/7 |
| Idle RSS (MiB) | 7.859 (7.828–7.891) | 44.406 (43.969–45.922) | 7/7 |
| Peak sampled RSS (MiB) | 17.906 (17.859–17.953) | 58.547 (57.891–60.000) | 7/7 |

## TCP redundant audio startup

Both servers completed all 3 calls. System load average (one minute) started at 6.14 and ended at 5.52.

| Metric | BloodKit Core | LiveKit 1.14.1 | BloodKit lower |
|---|---:|---:|---:|
| Both joins plus first audio (ms) | 467.154 (466.606–467.672) | 2,069.325 (2,069.044–2,069.598) | 3/3 |
| Publish to first audio (ms) | 41.524 (41.001–41.632) | 41.740 (41.169–41.847) | 2/3 |

## UDP redundant audio startup

Both servers completed all 3 calls. System load average (one minute) started at 5.52 and ended at 6.52.

| Metric | BloodKit Core | LiveKit 1.14.1 | BloodKit lower |
|---|---:|---:|---:|
| Both joins plus first audio (ms) | 80.040 (68.345–119.882) | 208.423 (207.541–208.882) | 3/3 |
| Publish to first audio (ms) | 41.593 (41.524–52.247) | 180.783 (180.732–181.103) | 3/3 |

## Room control

Both servers passed 2,000/2,000 timed requests. Each trial runs five warmup cycles and 100 timed cycles. A cycle creates a room, lists it, lists its participants and deletes it. Latency covers the local HTTP exchange. CPU covers the whole timed batch.

| Metric | BloodKit Core | LiveKit 1.14.1 | BloodKit lower |
|---|---:|---:|---:|
| CPU per 400 requests (ms) | 10.075 (9.961–11.113) | 107.393 (102.243–125.105) | 5/5 |
| Latency p50 (ms) | 0.124 (0.121–0.127) | 0.254 (0.233–0.269) | 5/5 |
| Latency p95 (ms) | 0.143 (0.139–0.199) | 0.385 (0.366–0.435) | 5/5 |
| Peak sampled RSS (MiB) | 7.875 (7.844–7.984) | 59.266 (57.656–59.609) | 5/5 |

## Reproduce on macOS

Install the [native prerequisites](../runtime/README.md), Go 1.26, Python 3.11+ and the stock LiveKit 1.14.1 binary. The harness uses sandbox-exec and temporary credentials. Raw local JSON can include paths or diagnostics. The published data retains numerical observations, build information and hashes.

```sh
export GOMAXPROCS=2 BLOOD_JOBS=3
python3 scripts/update_pstack.py fetch --dest .pstack/plugin
scripts/ci-linux-runtime.sh
# Rebuild with the default Blood toolchain used for the measurements.
env -u BLOOD_CC blood build bloodkit_runtime.main --offline --release -o dist/bloodkit-host
(cd benchmarks/probe && go mod download && go mod verify && go test ./... && ./go-tcp.sh test ./... && go build -trimpath -o ../../dist/probe . && ./go-tcp.sh build -trimpath -o ../../dist/probe-tcp .)
LK="$(command -v livekit-server)"
"$LK" --version
python3 benchmarks/media/bench.py --livekit "$LK" --tcp-only --workload data --trials 8 > dist/tcp.json
python3 benchmarks/media/bench.py --livekit "$LK" --tcp-only --workload voice --trials 7 > dist/voice.json
python3 benchmarks/media/bench.py --livekit "$LK" --workload data --trials 7 > dist/udp.json
python3 benchmarks/media/bench.py --livekit "$LK" --tcp-only --workload startup --red --trials 3 > dist/red.json
python3 benchmarks/media/bench.py --livekit "$LK" --workload startup --red --trials 3 > dist/redudp.json
python3 benchmarks/control/bench.py --livekit "$LK" --cycles 100 --trials 5 > dist/control.json
```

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
