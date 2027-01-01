package main

import (
	"time"

	"github.com/pion/interceptor"
	"github.com/pion/rtp"
)

// Both peers use this process's monotonic clock. Observe the actual packetizer
// output without changing the SDK track, payload, pacing or default interceptors.
// Only this probe's single published audio stream is measured.
type frameID struct {
	timestamp uint32
	sequence  uint16
}

type frameWriter struct {
	interceptor.NoOp
	capture *audioCapture
}

func (c *audioCapture) NewInterceptor(string) (interceptor.Interceptor, error) {
	return &frameWriter{capture: c}, nil
}

func (w *frameWriter) BindLocalStream(_ *interceptor.StreamInfo, next interceptor.RTPWriter) interceptor.RTPWriter {
	return interceptor.RTPWriterFunc(func(h *rtp.Header, data []byte, attr interceptor.Attributes) (int, error) {
		w.capture.mark(frameID{h.Timestamp, h.SequenceNumber})
		return next.Write(h, data, attr)
	})
}

func (c *audioCapture) mark(id frameID) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.sent == nil {
		c.sent = make(map[frameID]time.Time)
	}
	if _, exists := c.sent[id]; exists {
		// Retransmissions are ambiguous. Never report an inferred transit time.
		c.sent[id] = time.Time{}
	} else if len(c.sent) < maxGaps {
		c.sent[id] = c.now()
	}
}
