package main

import (
	"bytes"
	"testing"
)

func TestREDPayload(t *testing.T) {
	var p redPayloader
	// PT 111, with the first packet containing only the primary block.
	frame := []byte{0xf8, 0xff, 0xfe}
	check := func(want []byte) {
		t.Helper()
		packets := p.Payload(1200, frame)
		if len(packets) != 1 || !bytes.Equal(packets[0], want) {
			t.Fatalf("got %x, want one RED payload %x", packets, want)
		}
	}
	check([]byte{0x6f, 0xf8, 0xff, 0xfe})

	// Reuse the input buffer to distinguish previous and current frames.
	// 0xef sets F on PT 111, then 960 ticks of offset and a 3-byte length.
	frame[2] = 0xfd
	check([]byte{0xef, 0x0f, 0x00, 0x03, 0x6f, 0xf8, 0xff, 0xfe, 0xf8, 0xff, 0xfd})
	frame[2] = 0xfc
	check([]byte{0xef, 0x0f, 0x00, 0x03, 0x6f, 0xf8, 0xff, 0xfd, 0xf8, 0xff, 0xfc})

	primary, redundant, ok := parseREDPayload([]byte{0xef, 0x0f, 0x00, 0x03, 0x6f, 0xf8, 0xff, 0xfd, 0xf8, 0xff, 0xfc})
	if !ok || redundant != 1 || !bytes.Equal(primary, []byte{0xf8, 0xff, 0xfc}) {
		t.Fatalf("parseREDPayload got (%x, %d, %t)", primary, redundant, ok)
	}
}
