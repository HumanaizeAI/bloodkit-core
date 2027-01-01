package main

import (
	"net"
	"testing"
	"time"

	"github.com/livekit/protocol/logger"
	lksdk "github.com/livekit/server-sdk-go/v2"
	"github.com/pion/webrtc/v4"
)

// Run with ./go-tcp.sh test. The peer accepts only ICE-TCP, like both servers
// under bench.py --tcp-only.
func TestSDKConnectsOverICETCP(t *testing.T) {
	if iceTCP == "" {
		t.Skip("needs ./go-tcp.sh test")
	}
	listener, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	var se webrtc.SettingEngine
	se.SetNetworkTypes([]webrtc.NetworkType{webrtc.NetworkTypeTCP4})
	se.SetIncludeLoopbackCandidate(true)
	se.SetIPFilter(net.IP.IsLoopback)
	mux := webrtc.NewICETCPMux(nil, listener, 8)
	defer mux.Close()
	se.SetICETCPMux(mux)
	server, err := webrtc.NewAPI(webrtc.WithSettingEngine(se)).NewPeerConnection(webrtc.Configuration{})
	if err != nil {
		t.Fatal(err)
	}
	defer server.Close()
	transport, err := lksdk.NewPCTransport(lksdk.PCTransportParams{})
	if err != nil {
		t.Fatal(err)
	}
	defer transport.Close()
	transport.SetLogger(logger.GetDiscardLogger())
	client := transport.PeerConnection()

	channel, err := client.CreateDataChannel("tcp", nil)
	if err != nil {
		t.Fatal(err)
	}
	opened := make(chan struct{})
	channel.OnOpen(func() { close(opened) })
	describe := func(from, to *webrtc.PeerConnection, create func() (webrtc.SessionDescription, error)) {
		t.Helper()
		gathered := webrtc.GatheringCompletePromise(from)
		description, err := create()
		if err == nil {
			err = from.SetLocalDescription(description)
		}
		if err != nil {
			t.Fatal(err)
		}
		<-gathered
		if err := to.SetRemoteDescription(*from.LocalDescription()); err != nil {
			t.Fatal(err)
		}
	}
	describe(client, server, func() (webrtc.SessionDescription, error) { return client.CreateOffer(nil) })
	describe(server, client, func() (webrtc.SessionDescription, error) { return server.CreateAnswer(nil) })
	select {
	case <-opened:
	case <-time.After(5 * time.Second):
		t.Fatal("SDK did not connect over ICE-TCP")
	}
	pair, err := client.SCTP().Transport().ICETransport().GetSelectedCandidatePair()
	if err != nil {
		t.Fatal(err)
	}
	if port := listener.Addr().(*net.TCPAddr).Port; !matchesTransport(pair, port) || pair.Local.Address != "127.0.0.1" {
		t.Fatalf("selected %v", pair)
	}
}
