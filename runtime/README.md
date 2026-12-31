# Run the audio server

Start on loopback. The host holds room state in memory. The standalone build provides transport and dispatch, while your application provides agent logic and issues participant tokens.

## Docker

Build from the repository root. The build downloads the pinned Blood compiler and libjuice, verifies their checksums and runs tests. The final container runs as UID 65534.

```sh
docker build -f runtime/Dockerfile.native -t bloodkit-core .
docker run --rm --network none bloodkit-core --self-check
docker run --rm --network none bloodkit-core --smoke
```

The first command after the build checks ABI 2 and transport libraries. The second exercises local ICE, DTLS, SRTP, packet forwarding and synthetic data delivery. It exits after a short test.

## Native build

Install Git, Python 3.11+ and [Blood 0.0.26](https://github.com/anomalyco/blood/releases/tag/v0.0.26). Put the compiler on your PATH, keeping its bundled resources beside it.

On Ubuntu 24.04 or Debian 12, review and run `scripts/linux-deps.sh`. It installs system packages and builds libjuice 1.7.7 under `/usr/local`. On Apple Silicon with Homebrew under `/opt/homebrew`, install Xcode Command Line Tools and run `brew install openssl@3 srtp libjuice libusrsctp`.

```sh
python3 scripts/update_pstack.py fetch --dest .pstack/plugin
scripts/ci-linux-runtime.sh
```

The script runs the offline test suite and builds `dist/bloodkit-host`, `dist/libbloodkit.a` and `dist/bloodkit.h`. Use the header and archive together. Check `bk_abi_version()` before using the packet API.

## Start a local server

The helper below writes a new, owner-only JSON file with fresh random credentials. It binds to 127.0.0.1, limits the example tenant to two rooms and refuses to overwrite a file. Keep this file outside the repository.

```sh
cfgdir="$(mktemp -d)"
python3 scripts/local_config.py "$cfgdir/host.json"
./dist/bloodkit-host --config "$cfgdir/host.json"
```

From another terminal, `curl -fsS http://127.0.0.1:7880/` should print `OK`. An unauthenticated request to `/metrics` should return 401. Stop the host with Ctrl+C, then remove the temporary file from the first terminal.

```sh
rm "$cfgdir/host.json"
rmdir "$cfgdir"
```

For Docker on a Linux host, use the same config and run the container under your own non-root UID so it can read the 0600 file. The example uses the host network so the loopback listener and media sockets stay reachable from the host.

```sh
docker run --rm --network host --user "$(id -u):$(id -g)" \
  --mount "type=bind,src=$cfgdir/host.json,dst=/host.json,readonly" \
  bloodkit-core --config /host.json
```

The [benchmark runner](../benchmarks/README.md) creates its own temporary configuration and starts both peers. You can run it independently of the listener above.

## Supported surface

| Endpoint | Purpose |
|---|---|
| `GET /` | Health |
| `GET /metrics` | Prometheus text with HTTP Basic authentication |
| `/rtc`, `/rtc/validate` | Participant signaling and token validation |
| `/agent` | External agent worker signaling |
| `/twirp/livekit.RoomService/` | CreateRoom, ListRooms, DeleteRoom, ListParticipants, RemoveParticipant |
| `/twirp/livekit.AgentDispatchService/` | CreateDispatch, ListDispatch, DeleteDispatch |

Use a separate tenant key and a high-entropy secret of at least 32 bytes for each tenant. Keep signing credentials on a trusted server. Give clients only short-lived tokens with the needed room grants. Keep metrics private and protect signaling with TLS. Avoid logging request URLs that contain tokens. The optional worker `public_url` must use WSS outside loopback.

This release supplies a single-node runtime, native build and container recipe. Public routing, certificates, firewall rules, TURN capacity, persistent storage, high availability, provider integrations and monitoring infrastructure remain the operator's responsibility. The checks here establish local behavior only. Validate network traversal, authentication, recovery and load in an isolated staging environment before considering live traffic.
