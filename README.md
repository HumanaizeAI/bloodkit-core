<picture>
  <source media="(prefers-color-scheme: dark)" srcset=".github/assets/bloodkit-dark.svg">
  <img src=".github/assets/bloodkit.svg" width="280" alt="BloodKit">
</picture>

# BloodKit Core

**A self-hosted WebRTC audio server for a call between two peers.** Run the server on one machine or embed its RTP packet library through a C interface.

Built by [Humanaize Labs](https://humanaizelabs.com/) in Blood and C. **Experimental alpha** · [Setup](runtime/README.md) · [Benchmarks](benchmarks/README.md) · [Apache 2.0](LICENSE)

<a href="https://github.com/HumanaizeAI/bloodkit-core/releases/download/v0.1.0-alpha.1/BloodKit-Core.mp4">
  <picture>
    <source media="(prefers-reduced-motion: reduce)" srcset=".github/assets/poster.jpg">
    <img alt="Watch the 24-second BloodKit launch film. Earlier local benchmarks compare voice memory and room API performance." src=".github/assets/launch.webp" width="840">
  </picture>
</a>

[Watch the launch film with sound · 24 seconds, 1080p](https://github.com/HumanaizeAI/bloodkit-core/releases/download/v0.1.0-alpha.1/BloodKit-Core.mp4) · [Read the figures shown in the film](benchmarks/README.md#launch-film)

The film uses earlier builds. The measurements below come from this release against stock LiveKit Server 1.14.1.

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

## Where it saves resources, and where it takes longer

On one Apple Silicon Mac, the median maximum memory sample during a two-peer call fell from **56.30 to 16.08 MiB**. The first audio packet took **181 ms longer** to arrive. Use that tradeoff to decide which experiment to try next.

| Local measurement | LiveKit 1.14.1 | BloodKit Core | Change |
|---|---:|---:|---:|
| Idle resident memory | 44.48 MiB | 8.30 MiB | 81% lower |
| Highest sampled call memory | 56.30 MiB | 16.08 MiB | 71% lower |
| Steady call CPU time per second | 14.71 ms | 14.02 ms | 5% lower |
| Idle CPU time per second | 0.10 ms | 4.26 ms | 4.16 ms more |
| Publish to first audio packet | 181 ms | 362 ms | 181 ms slower |
| Reliable data round trip, p95 | 1.52 ms | 4.94 ms | 3.42 ms slower |
| Room API CPU time per 400 requests | 102.21 ms | 9.98 ms | 90% lower |
| Room API latency, p95 | 351 µs | 151 µs | 57% lower |

Both servers passed **7/7 voice calls, 3/3 RED startup checks and 2,000/2,000 timed room requests**. These are local medians. The workloads measure different things. The room API CPU reduction applies only to room operations. Call capacity, carrier networks and monthly hosting costs were outside this test.

[Reproduce the comparison](benchmarks/README.md) · [Download every trial as JSON](benchmarks/results.json)

## Is it a fit?

Use this alpha for local audio experiments, protocol tests and packet processing. It implements part of the [LiveKit](https://github.com/livekit/livekit) protocol. If you need video conferencing, distributed routing, SIP, recording, seamless session recovery or broad SDK compatibility, use a stack that already supports those requirements. Test interoperability with your specific client version before any deployment.

## Contribute

Read [CONTRIBUTING.md](CONTRIBUTING.md) for the toolchain, PStack checks and regression tests. Report sensitive issues through [private vulnerability reporting](SECURITY.md).

[Apache License 2.0](LICENSE) · [Attribution and modifications](NOTICE). BloodKit Core is an independent project.
