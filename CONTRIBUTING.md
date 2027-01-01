# Contributing to BloodKit Core

Start with the [native setup](runtime/README.md). For Blood syntax and the current standard library, use `blood guide` and `blood guide std`. Run the following from the root.

```sh
python3 scripts/update_pstack.py fetch --dest .pstack/plugin
scripts/ci-linux-runtime.sh
(cd benchmarks/probe && go test -mod=readonly ./... && ./go-tcp.sh test -mod=readonly ./... && go mod verify)
```

Use the pinned PStack playbook in [AGENTS.md](AGENTS.md). Add a failing test that demonstrates the issue before fixing it. Prefer injected time, synthetic packets and loopback connections. Add a narrowly scoped lint rule and a failing mutation example when a recurring mistake is mechanically recognizable.

BK019–BK021 guard encoded message size, lazy SCTP initialization and negotiated RTP
payload types. BK022 checks for both TCP wakeups. BK023–BK025 protect DTLS route
readiness, datagram boundaries and ICE role selection. The transport tests exercise
the packet paths independently of these source checks.

The test runner records failing Blood test names. Commit the updated `scripts/regression-tests.json` with the fix so later changes cannot silently remove coverage. Never copy raw logs or credentials into the test index.

Install Gitleaks 8.30.1, stage just your intended changes and run `python3 scripts/check_release.py`. Review the staged diff and test instructions before submitting a change. Include the operating system, compiler version and commands you ran. Use [private reporting](SECURITY.md) for security issues.
