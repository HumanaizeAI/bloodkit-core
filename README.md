<picture>
  <source media="(prefers-color-scheme: dark)" srcset=".github/assets/bloodkit-dark.svg">
  <img src=".github/assets/bloodkit.svg" width="280" alt="BloodKit">
</picture>

# BloodKit Core

**A self-hosted WebRTC audio server for a call between two peers.** Run the server on one machine or embed its RTP packet library through a C interface.

Built by [Humanaize Labs](https://humanaizelabs.com/) in Blood and C. **Experimental alpha** · [Setup](runtime/README.md) · [Benchmarks](benchmarks/README.md) · [Apache 2.0](LICENSE)

<a href="https://github.com/HumanaizeAI/bloodkit-core/releases/download/v0.1.0-alpha.2/BloodKit-Core.mp4">
  <picture>
    <source media="(prefers-reduced-motion: reduce)" srcset=".github/assets/poster.jpg">
    <img alt="Watch the 26.5-second BloodKit launch film. Local UDP benchmarks compare connect time and memory against stock LiveKit Server 1.14.1." src=".github/assets/launch.webp" width="840">
  </picture>
</a>

[Watch the launch film with sound · 26.5 seconds, 1080p](https://github.com/HumanaizeAI/bloodkit-core/releases/download/v0.1.0-alpha.2/BloodKit-Core.mp4) · [Read the benchmark tables](benchmarks/README.md)

All figures in the film come from the same-machine UDP benchmark run against stock LiveKit Server 1.14.1 below.

## What fits in one process

- **Calls.** Exchange Opus audio and reliable data messages, with ICE, DTLS-SRTP and SCTP handled by native libraries.
- **Rooms.** Create and close rooms, check participants, dispatch an external agent and collect authenticated Prometheus metrics.
- **Packets.** Use the standalone ABI 2 library for RTP sequence tracking, playout delay and redundant audio (RED). The server runs without Go. The optional benchmark client uses Go.

## Try it locally

From the repository root, with Docker running, build and run an isolated loopback check.

```sh
docker build -f runtime/Dockerfile.native -t bloodkit-core .
docker run --rm --network none bloodkit-core --self-check
docker run --rm --network none bloodkit-core --smoke
```

The smoke test negotiates a local connection, verifies the DTLS fingerprint and forwards ten protected audio packets. No microphone or cloud account is needed. See the [host guide](runtime/README.md) to start a listener, build from source or connect a benchmark client.

## How quickly does audio arrive?

Two clients joined a fresh room on the same Mac. One published synthetic Opus audio while the other echoed reliable messages. Each column shows the median across calls. The final column counts paired trials where BloodKit measured lower.

| Local measurement | BloodKit Core | LiveKit 1.14.1 | BloodKit lower |
|---|---:|---:|---:|
| TCP voice · two joins and first audio (ms) | 469.552 | 2,072.743 | 7/7 |
| TCP voice · publish to first audio (ms) | 41.903 | 42.463 | 6/7 |
| TCP voice · audio packet transit p95 (ms) | 0.489 | 0.770 | 7/7 |
| TCP voice · message round trip p95 (ms) | 1.427 | 2.000 | 6/7 |
| TCP voice · peak sampled RSS (MiB) | 16.250 | 56.266 | 7/7 |
| TCP voice · steady CPU (ms/s) | 29.712 | 25.510 | 3/7 |
| TCP sustained · message round trip p95 (ms) | 0.940 | 0.976 | 4/8 |
| UDP sustained · two joins and first audio (ms) | 68.299 | 210.001 | 7/7 |
| UDP sustained · message round trip p95 (ms) | 1.087 | 1.160 | 5/7 |
| UDP sustained · audio packet transit p95 (ms) | 0.433 | 0.489 | 4/7 |
| Room API · CPU per 400 requests (ms) | 10.075 | 107.393 | 5/5 |
| Room API · request p95 (ms) | 0.143 | 0.385 | 5/5 |

In the first series both servers completed 28 calls, including six redundant audio startup tests, and 2,000 timed room requests. Most of the TCP startup difference came from joining the room. After publication, median first audio was within a millisecond of LiveKit. BloodKit's message p95 was below 0.99 ms in 5 of 8 sustained TCP messaging calls and 3 of 12 TCP voice calls, including five follow-up calls per server. Scheduler delays and audio gaps remain visible in the individual runs.

Use these results for local comparisons. Wide-area latency, production capacity and hosting bills require separate measurements.

[Reproduce the comparison](benchmarks/README.md) · [Download all trials](benchmarks/transport.json) · [First alpha results](benchmarks/results.json)

## Is it a fit?

Use this alpha for local audio experiments, protocol tests and packet processing. It implements part of the [LiveKit](https://github.com/livekit/livekit) protocol. If you need video conferencing, distributed routing, SIP, recording, seamless session recovery or broad SDK compatibility, use a stack that already supports those requirements. Test interoperability with your specific client version before any deployment.

## Contribute

Read [CONTRIBUTING.md](CONTRIBUTING.md) for the toolchain, PStack checks and regression tests. Report sensitive issues through [private vulnerability reporting](SECURITY.md).

[Apache License 2.0](LICENSE) · [Attribution and modifications](NOTICE). BloodKit Core is an independent project.
