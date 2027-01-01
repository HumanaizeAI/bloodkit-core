package main

import (
	"testing"
	"time"

	"github.com/pion/webrtc/v4"
)

func TestMatchesTransport(t *testing.T) {
	tcp, udp := webrtc.ICEProtocolTCP, webrtc.ICEProtocolUDP
	for _, tc := range []struct {
		local, remote webrtc.ICEProtocol
		port          int
		ok            bool
	}{
		{tcp, tcp, 7881, true},
		{udp, udp, 0, true},
		{udp, udp, 7881, false},
		{udp, tcp, 7881, false},
		{tcp, udp, 7881, false},
		{tcp, tcp, 7882, false},
	} {
		pair := &webrtc.ICECandidatePair{
			Local:  &webrtc.ICECandidate{Protocol: tc.local},
			Remote: &webrtc.ICECandidate{Protocol: tc.remote, Port: 7881},
		}
		if got := matchesTransport(pair, tc.port); got != tc.ok {
			t.Errorf("%+v: got %v", tc, got)
		}
	}
}

func TestValidURL(t *testing.T) {
	for _, value := range []string{"ws://127.0.0.1:1", "ws://127.0.0.1:65535"} {
		if !validURL(value) {
			t.Errorf("rejected loopback URL %q", value)
		}
	}
	for _, value := range []string{
		"",
		"http://127.0.0.1:7880",
		"wss://127.0.0.1:7880",
		"ws://localhost:7880",
		"ws://127.0.0.2:7880",
		"ws://[::1]:7880",
		"ws://127.0.0.1",
		"ws://127.0.0.1:0",
		"ws://127.0.0.1:65536",
		"ws://127.0.0.1:7880@host",
		"ws://127.0.0.1:7880/rtc",
		"ws://127.0.0.1:7880?token=example",
		"ws://127.0.0.1:7880#fragment",
	} {
		if validURL(value) {
			t.Errorf("accepted invalid URL %q", value)
		}
	}
}

func TestNearestRank(t *testing.T) {
	samples := make([]time.Duration, 20)
	for i := range samples {
		samples[i] = time.Duration(i+1) * time.Millisecond
	}
	if got := nearestRank(samples, 50); got != 10 {
		t.Errorf("p50 = %v ms, want 10", got)
	}
	if got := nearestRank(samples, 95); got != 19 {
		t.Errorf("p95 = %v ms, want 19", got)
	}
	if got := nearestRank([]time.Duration{500 * time.Microsecond}, 95); got != 0.5 {
		t.Errorf("single-sample p95 = %v ms, want 0.5", got)
	}
}

func TestAudioCapture(t *testing.T) {
	now := time.Unix(1, 0)
	c := audioCapture{now: func() time.Time { return now }}
	c.record(now, frameID{})
	c.begin()
	c.record(now.Add(-time.Millisecond), frameID{}) // Late validation of a warmup packet.
	for ms := 101; ms > 0; ms-- {
		now = now.Add(time.Duration(ms) * time.Millisecond)
		c.record(now, frameID{})
	}
	now = now.Add(150 * time.Millisecond)
	n, p := c.finish(true)
	if c.record(now, frameID{}) != 104 || c.packets != 101 || n != 101 || p == nil || p.Gaps != 100 ||
		p.WindowMS != 5301 || p.SpanMS != 5050 || p.MaxSilenceMS != 150 || p.MaxGapMS != 100 ||
		p.Over40MS != 60 || p.Percentiles["p50"] != 50 || p.Percentiles["p95"] != 95 || p.Percentiles["p99"] != 99 {
		t.Fatalf("packets=%d playback=%+v", n, p)
	}

	for _, packets := range []int{0, 1, 2, maxGaps + 2} {
		now := time.Unix(1, 0)
		c := audioCapture{now: func() time.Time { return now }}
		c.begin()
		for i := range packets {
			now = now.Add(time.Duration(i) * time.Microsecond)
			c.record(now, frameID{})
		}
		n, p := c.finish(packets != 2) // Two packets during a startup-only run.
		if n != uint64(packets) || len(c.gaps) > maxGaps || (packets <= 2 && p != nil) ||
			(packets > 2 && (p == nil || p.Percentiles != nil || p.Gaps != maxGaps+1 || p.MaxGapMS != 65.537)) {
			t.Fatalf("packets=%d playback=%+v", n, p)
		}
	}
}

func TestAudioTransitRequiresUniquePackets(t *testing.T) {
	for _, mode := range []string{"valid", "repeated", "rewrite"} {
		t.Run(mode, func(t *testing.T) {
			now := time.Unix(1, 0)
			c := audioCapture{now: func() time.Time { return now }}
			c.begin()
			for i := 0; i < 3; i++ {
				id := frameID{uint32(i * 960), uint16(65534 + i)}
				c.mark(id)
				if i == 1 && mode == "repeated" {
					c.mark(id)
				}
				if i == 1 && mode == "rewrite" {
					id.timestamp++
				}
				c.record(now.Add(time.Duration(i+1)*time.Millisecond), id)
				now = now.Add(20 * time.Millisecond)
			}
			_, p := c.finish(true)
			if mode == "valid" {
				if p.TransitSamples != 3 || p.TransitP95MS != 3 || p.TransitP50MS != 2 {
					t.Fatal(p)
				}
			} else if p.TransitSamples != 2 || p.TransitP95MS != 0 {
				t.Fatal("incomplete timing set", p)
			}
		})
	}
}

func TestReliableDataSequence(t *testing.T) {
	const heldID = 20 + 500 + 1 // warmup and measured requests, then cancellation
	// All timestamps are identical. Only the kind and ID determine order.
	accept := func(s *dataSequence, kind eventKind, id uint64) {
		t.Helper()
		if err := s.check(dataEvent{kind: kind, id: id}); err != nil {
			t.Fatal(err)
		}
	}
	reject := func(s *dataSequence, kind eventKind, id uint64) {
		t.Helper()
		if err := s.check(dataEvent{kind: kind, id: id}); err == nil {
			t.Errorf("%s accepted unexpected kind %d id %d", s.topic, kind, id)
		}
	}
	prefix := func(topic string, kind eventKind, count uint64) *dataSequence {
		t.Helper()
		s := &dataSequence{topic: topic, heldID: heldID}
		for id := uint64(1); id <= count; id++ {
			accept(s, kind, id)
		}
		return s
	}

	req := prefix(requestTopic, request, heldID-1)
	res := prefix(ackTopic, ack, heldID-1)
	accept(req, hold, heldID)
	accept(req, cancel, heldID)
	accept(res, cancelAck, heldID)
	accept(req, request, heldID+1)
	accept(res, ack, heldID)
	accept(res, ack, heldID+1)
	reject(req, request, heldID+1)
	reject(res, ack, heldID+1)

	reject(prefix(requestTopic, request, 400), request, 402) // gap
	reject(prefix(ackTopic, ack, 400), ack, 400)             // duplicate
	reject(prefix(requestTopic, request, 400), hold, 401)    // early hold

	req = prefix(requestTopic, request, heldID-1)
	accept(req, hold, heldID)
	reject(req, hold, heldID)
	res = prefix(ackTopic, ack, heldID-1)
	accept(res, cancelAck, heldID)
	reject(res, ack, heldID+1) // fresh ACK before stale ACK
}
