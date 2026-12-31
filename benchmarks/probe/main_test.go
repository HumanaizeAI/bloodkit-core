package main

import (
	"testing"
	"time"
)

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
