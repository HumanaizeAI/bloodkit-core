package main

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"sync/atomic"
	"time"

	lksdk "github.com/livekit/server-sdk-go/v2"
)

const (
	requestTopic = "voiceprobe.request"
	ackTopic     = "voiceprobe.ack"
)

type eventKind byte

const (
	request eventKind = iota + 1
	ack
	hold
	cancel
	cancelAck
)

type dataEvent struct {
	kind eventKind
	id   uint64
	at   time.Time
}

// Each direction has one packet per round trip, then three for cancellation:
// hold, cancel, request on one side and cancelAck, stale ACK, fresh ACK on the other.
type dataSequence struct {
	topic    string
	heldID   uint64
	received atomic.Uint64
}

func (s *dataSequence) check(event dataEvent) error {
	n := s.received.Add(1)
	id := n
	req, reply := request, ack
	switch {
	case n == s.heldID:
		req, reply = hold, cancelAck
	case n == s.heldID+1:
		req, id = cancel, s.heldID
	case n == s.heldID+2:
		id = s.heldID + 1
	case n > s.heldID+2:
		return fmt.Errorf("%s: unexpected extra packet %d", s.topic, n)
	}
	want := req
	if s.topic == ackTopic {
		want = reply
	}
	if event.kind != want || event.id != id {
		return fmt.Errorf("%s packet %d: got kind %d id %d, want kind %d id %d", s.topic, n, event.kind, event.id, want, id)
	}
	return nil
}

func receiveData(ctx context.Context, stop context.CancelCauseFunc, callback *lksdk.RoomCallback, peer, topic string, heldID uint64) <-chan dataEvent {
	inbox := make(chan dataEvent, 8)
	sequence := dataSequence{topic: topic, heldID: heldID}
	callback.OnDataPacket = func(packet lksdk.DataPacket, params lksdk.DataReceiveParams) {
		at := time.Now()
		user, ok := packet.(*lksdk.UserDataPacket)
		if !ok || params.SenderIdentity != peer || params.Topic != topic || len(user.Payload) != 9 {
			return
		}
		event := dataEvent{eventKind(user.Payload[0]), binary.BigEndian.Uint64(user.Payload[1:]), at}
		if err := sequence.check(event); err != nil {
			stop(err)
			return
		}
		select {
		case inbox <- event:
		case <-ctx.Done():
		}
	}
	return inbox
}

func sendData(participant *lksdk.LocalParticipant, destination, topic string, kind eventKind, id uint64) error {
	payload := binary.BigEndian.AppendUint64([]byte{byte(kind)}, id)
	err := participant.PublishDataPacket(lksdk.UserData(payload),
		lksdk.WithDataPublishTopic(topic),
		lksdk.WithDataPublishDestination([]string{destination}),
		lksdk.WithDataPublishReliable(true),
	)
	if err != nil {
		return fmt.Errorf("reliable data publish failed on %s", topic)
	}
	return nil
}

func respond(ctx context.Context, participant *lksdk.LocalParticipant, inbox <-chan dataEvent) error {
	// This peer echoes request IDs. It holds one test reply to exercise cancellation.
	var held, stale uint64
	for {
		select {
		case <-ctx.Done():
			return nil
		case event := <-inbox:
			switch event.kind {
			case hold:
				held = event.id
			case cancel:
				if held != event.id {
					return errors.New("receiver got a cancellation for an unknown request")
				}
				stale, held = held, 0
				if err := sendData(participant, publisherID, ackTopic, cancelAck, event.id); err != nil {
					return err
				}
			case request:
				if stale != 0 {
					if err := sendData(participant, publisherID, ackTopic, ack, stale); err != nil {
						return err
					}
					stale = 0
				}
				if err := sendData(participant, publisherID, ackTopic, ack, event.id); err != nil {
					return err
				}
			default:
				return errors.New("receiver got an unexpected request event")
			}
		}
	}
}

func roundTrip(ctx context.Context, publisher *lksdk.LocalParticipant, inbox <-chan dataEvent, timeout time.Duration, id uint64) (time.Duration, error) {
	start := time.Now()
	if err := sendData(publisher, subscriberID, requestTopic, request, id); err != nil {
		return 0, err
	}
	reply, err := waitFor(ctx, timeout, inbox, "data acknowledgement")
	if err != nil {
		return 0, err
	}
	if reply.kind != ack || reply.id != id {
		return 0, errors.New("received a data acknowledgement for the wrong request")
	}
	return reply.at.Sub(start), nil
}

func probeCancel(ctx context.Context, publisher *lksdk.LocalParticipant, inbox <-chan dataEvent, timeout time.Duration, heldID uint64) (cancelReport, error) {
	if err := sendData(publisher, subscriberID, requestTopic, hold, heldID); err != nil {
		return cancelReport{}, err
	}
	start := time.Now()
	if err := sendData(publisher, subscriberID, requestTopic, cancel, heldID); err != nil {
		return cancelReport{}, err
	}
	reply, err := waitFor(ctx, timeout, inbox, "cancel acknowledgement")
	if err != nil {
		return cancelReport{}, err
	}
	if reply.kind != cancelAck || reply.id != heldID {
		return cancelReport{}, errors.New("received the wrong cancel acknowledgement")
	}

	// The subscriber injects the canceled request's late ACK ahead of the
	// new ACK on the same reliable ordered data channel.
	nextID := heldID + 1
	if err := sendData(publisher, subscriberID, requestTopic, request, nextID); err != nil {
		return cancelReport{}, err
	}
	result := cancelReport{AckRTTMS: milliseconds(reply.at.Sub(start))}
	ctx, cancelWait := context.WithTimeout(ctx, timeout)
	defer cancelWait()
	for {
		select {
		case <-ctx.Done():
			return cancelReport{}, errors.New("post-cancel data acknowledgement timed out or was interrupted")
		case reply := <-inbox:
			switch {
			case reply.kind == ack && reply.id == heldID:
				result.StaleAcksIgnored++
			case reply.kind == ack && reply.id == nextID && result.StaleAcksIgnored == 1:
				return result, nil
			default:
				return cancelReport{}, errors.New("unexpected post-cancel acknowledgement sequence")
			}
		}
	}
}
