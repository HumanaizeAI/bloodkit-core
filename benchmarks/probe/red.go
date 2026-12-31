package main

import (
	"encoding/binary"
	"time"

	"github.com/livekit/protocol/codecs"
	"github.com/pion/rtp"
	"github.com/pion/webrtc/v4"
	"github.com/pion/webrtc/v4/pkg/media"
)

func newREDTrack() (webrtc.TrackLocal, func(media.Sample) error, error) {
	// Pion handles RTP sequencing and timestamps. Only the payload needs RED framing.
	track, err := webrtc.NewTrackLocalStaticSample(codecs.RedCodecParameters.RTPCodecCapability,
		"red-silence", publisherID, webrtc.WithPayloader(func(webrtc.RTPCodecCapability) (rtp.Payloader, error) {
			return &redPayloader{}, nil
		}))
	if err != nil {
		return nil, nil, err
	}
	return track, track.WriteSample, nil
}

type redPayloader struct {
	previous []byte
}

// Payload wraps a 20 ms Opus frame with one frame of redundancy after startup.
// The probe sends consecutive packets without introducing loss or reordering.
func (p *redPayloader) Payload(_ uint16, frame []byte) [][]byte {
	pt := byte(codecs.OpusCodecParameters.PayloadType)
	payload := make([]byte, 0, 5+len(p.previous)+len(frame))
	if p.previous != nil {
		// RFC 2198 section 3: F, 7-bit PT, 14-bit timestamp offset, 10-bit length.
		offset := uint32(frameDuration * time.Duration(codecs.OpusCodecParameters.ClockRate) / time.Second)
		header := uint32(0x80|pt)<<24 | offset<<10 | uint32(len(p.previous))
		payload = binary.BigEndian.AppendUint32(payload, header)
	}
	payload = append(payload, pt)
	payload = append(payload, p.previous...)
	payload = append(payload, frame...)
	p.previous = append(p.previous[:0], frame...)
	return [][]byte{payload}
}

func parseREDPayload(raw []byte) (primary []byte, redundantBlocks int, ok bool) {
	var redundantLen int
	i := 0
	for i < len(raw) {
		if raw[i]&0x80 == 0 {
			start := i + 1 + redundantLen
			if start > len(raw) {
				return nil, 0, false
			}
			return raw[start:], redundantBlocks, true
		}
		if len(raw)-i < 4 {
			return nil, 0, false
		}
		redundantLen += int(binary.BigEndian.Uint16(raw[i+2:i+4]) & 0x03FF)
		redundantBlocks++
		i += 4
	}
	return nil, 0, false
}
