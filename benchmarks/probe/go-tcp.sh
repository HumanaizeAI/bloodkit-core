#!/bin/sh
# Run a go command with ICE-TCP enabled in the SDK: ./go-tcp.sh build|test [args]
#
# Pion offers only UDP by default and the LiveKit SDK does not expose that
# setting, so a stock probe ignores the server's TCP candidate. Patch a temporary
# copy of the SDK, leaving go.mod, the module cache and the UDP probe as is.
set -eu
command=${1:?usage: go-tcp.sh build|test [args]}
shift
module=github.com/livekit/server-sdk-go/v2
tmp=$(mktemp -d)
trap 'chmod -R u+w "$tmp"; rm -rf "$tmp"' EXIT
source=$(go list -m -f '{{.Dir}}' "$module")
cp -R "$source" "$tmp/sdk"
chmod -R u+w "$tmp/sdk"
awk '
	{ print }
	$0 == "\tse := webrtc.SettingEngine{}" {
		print "\tse.SetNetworkTypes([]webrtc.NetworkType{webrtc.NetworkTypeTCP4})"
		print "\tse.SetIncludeLoopbackCandidate(true)"
		print "\tse.SetIPFilter(net.IP.IsLoopback)"
		print "\tse.SetRemoteIPFilter(net.IP.IsLoopback)"
		found++
	}
	END { if (found != 1) { print "go-tcp.sh: unexpected SDK transport.go" > "/dev/stderr"; exit 1 } }
' "$source/transport.go" > "$tmp/sdk/transport.go"
cp go.mod go.sum "$tmp"
go mod edit -replace "$module=$tmp/sdk" "$tmp/go.mod"
# go test links this package under its import path instead of main.
go "$command" -modfile "$tmp/go.mod" \
	-ldflags "-X main.iceTCP=enabled -X $(go list -m).iceTCP=enabled" "$@"
