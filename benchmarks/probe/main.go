package main

import (
	"bytes"
	"context"
	"crypto/rand"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"net/http"
	"net/netip"
	"os"
	"os/signal"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync/atomic"
	"syscall"
	"time"

	"github.com/livekit/protocol/codecs"
	"github.com/livekit/protocol/livekit"
	"github.com/livekit/protocol/logger"
	lksdk "github.com/livekit/server-sdk-go/v2"
	"github.com/pion/stun/v3"
	"github.com/pion/webrtc/v4"
	"github.com/pion/webrtc/v4/pkg/media"
)

const (
	urlPrefix     = "ws://127.0.0.1:"
	publisherID   = "publisher"
	subscriberID  = "subscriber"
	frameDuration = 20 * time.Millisecond
)

var opusSilence = []byte{0xf8, 0xff, 0xfe}

type options struct {
	url       string
	red       bool
	redEncode bool
	samples   int
	warmup    int
	interval  time.Duration
	timeout   time.Duration
}

type report struct {
	SchemaVersion             int           `json:"schema_version"`
	GOMAXPROCS                int           `json:"gomaxprocs"`
	PublisherJoinMS           float64       `json:"publisher_join_ms"`
	SubscriberJoinMS          float64       `json:"subscriber_join_ms"`
	PublishToFirstAudioMS     float64       `json:"publish_to_first_audio_rtp_ms"`
	AudioPacketsReceived      uint64        `json:"audio_packets_received"`
	AudioPacketsDuringSamples uint64        `json:"audio_packets_during_samples"`
	AudioFrameDurationMS      float64       `json:"audio_frame_duration_ms"`
	DataRTT                   latencyReport `json:"data_rtt"`
	Cancel                    cancelReport  `json:"cancel"`
}

type latencyReport struct {
	Samples       int     `json:"samples"`
	WarmupSamples int     `json:"warmup_samples"`
	IntervalMS    float64 `json:"interval_ms"`
	P50MS         float64 `json:"p50_ms"`
	P95MS         float64 `json:"p95_ms"`
}

type cancelReport struct {
	AckRTTMS         float64 `json:"ack_rtt_ms"`
	StaleAcksIgnored int     `json:"stale_acks_ignored"`
}

func validURL(value string) bool {
	port, ok := strings.CutPrefix(value, urlPrefix)
	if !ok || port == "" || strings.Trim(port, "0123456789") != "" {
		return false
	}
	number, err := strconv.ParseUint(port, 10, 16)
	return err == nil && number != 0
}

func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, "voiceprobe:", err)
		os.Exit(1)
	}
}

func run() error {
	var opts options
	flag.StringVar(&opts.url, "url", "", "required LiveKit endpoint: ws://127.0.0.1:<port>")
	flag.BoolVar(&opts.red, "red", false, "publish RFC 2198 RED and receive plain Opus")
	flag.BoolVar(&opts.redEncode, "red-encode", false, "publish plain Opus and receive server-encoded RFC 2198 RED")
	flag.IntVar(&opts.samples, "samples", 200, "number of measured reliable-data round trips")
	flag.IntVar(&opts.warmup, "warmup", 20, "number of unmeasured reliable-data round trips")
	flag.DurationVar(&opts.interval, "interval", 5*time.Millisecond, "pause between round trips")
	flag.DurationVar(&opts.timeout, "timeout", 5*time.Second, "timeout per join, first audio, or data round trip")
	flag.Parse()

	if flag.NArg() != 0 || !validURL(opts.url) {
		return errors.New("provide --url ws://127.0.0.1:<port> with no additional arguments")
	}
	if opts.red && opts.redEncode {
		return errors.New("--red and --red-encode are mutually exclusive")
	}
	if opts.samples < 1 || opts.warmup < 1 || opts.interval < 0 || opts.timeout <= 0 {
		return errors.New("samples, warmup, and timeout must be positive and interval must be nonnegative")
	}
	key, secret := os.Getenv("LIVEKIT_API_KEY"), os.Getenv("LIVEKIT_API_SECRET")
	if key == "" || secret == "" {
		return errors.New("set LIVEKIT_API_KEY and LIVEKIT_API_SECRET")
	}

	if runtime.GOMAXPROCS(0) > 3 {
		runtime.GOMAXPROCS(3)
	}
	// The SDK uses the default client to validate a failed WebSocket handshake.
	http.DefaultClient.CheckRedirect = func(*http.Request, []*http.Request) error {
		return http.ErrUseLastResponse
	}
	lksdk.SetLogger(logger.GetDiscardLogger())

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	result, err := benchmark(ctx, opts, key, secret)
	if err != nil {
		return err
	}
	return json.NewEncoder(os.Stdout).Encode(result)
}

func benchmark(parent context.Context, opts options, key, secret string) (report, error) {
	ctx, stop := context.WithCancelCause(parent)

	var received atomic.Uint64
	firstAudio := make(chan time.Time, 1)
	publisherCB, subscriberCB := lksdk.NewRoomCallback(), lksdk.NewRoomCallback()
	for _, callback := range []*lksdk.RoomCallback{publisherCB, subscriberCB} {
		callback.OnReconnecting = func() { stop(errors.New("room began reconnecting")) }
		callback.OnDisconnected = func() { stop(errors.New("room disconnected")) }
	}
	subscriberCB.OnTrackSubscribed = func(track *webrtc.TrackRemote, pub *lksdk.RemoteTrackPublication, peer *lksdk.RemoteParticipant) {
		if peer.Identity() == publisherID && track.Kind() == webrtc.RTPCodecTypeAudio {
			if opts.red && !strings.EqualFold(pub.MimeType(), codecs.RedCodecParameters.MimeType) {
				stop(errors.New("server did not report a RED publication"))
				return
			}
			if opts.redEncode && !strings.EqualFold(pub.MimeType(), webrtc.MimeTypeOpus) {
				stop(errors.New("server did not report an Opus publication"))
				return
			}
			go readAudio(ctx, stop, track, opts.redEncode, &received, firstAudio)
		}
	}

	replies := receiveData(ctx, publisherCB, subscriberID, ackTopic)
	requests := receiveData(ctx, subscriberCB, publisherID, requestTopic)
	publisher := lksdk.NewRoom(publisherCB)
	subscriber := lksdk.NewRoom(subscriberCB)
	defer func() {
		stop(nil)
		subscriber.Disconnect()
		publisher.Disconnect()
	}()

	name := "voiceprobe-" + rand.Text()
	result := report{
		SchemaVersion:        1,
		GOMAXPROCS:           runtime.GOMAXPROCS(0),
		AudioFrameDurationMS: milliseconds(frameDuration),
	}
	var err error
	result.PublisherJoinMS, err = join(ctx, publisher, opts, key, secret, name, publisherID)
	if err != nil {
		return report{}, err
	}
	result.SubscriberJoinMS, err = join(ctx, subscriber, opts, key, secret, name, subscriberID)
	if err != nil {
		return report{}, err
	}
	go func() {
		if err := respond(ctx, subscriber.LocalParticipant, requests); err != nil {
			stop(err)
		}
	}()

	track, writeSample, err := newAudioTrack(opts.red)
	if err != nil {
		return report{}, errors.New("could not construct audio track")
	}
	start := time.Now()
	_, err = publisher.LocalParticipant.PublishTrack(track, &lksdk.TrackPublicationOptions{
		Name: "opus-silence", Source: livekit.TrackSource_MICROPHONE,
	})
	if err != nil {
		return report{}, errors.New("could not publish audio track")
	}
	go sendAudio(ctx, stop, writeSample)
	first, err := waitFor(ctx, opts.timeout, firstAudio, "first audio RTP")
	if err != nil {
		return report{}, err
	}
	result.PublishToFirstAudioMS = milliseconds(first.Sub(start))

	var id uint64
	for range opts.warmup {
		id++
		if _, err := roundTrip(ctx, publisher.LocalParticipant, replies, opts.timeout, id); err != nil {
			return report{}, fmt.Errorf("warmup %d: %w", id, err)
		}
		if err := pause(ctx, opts.interval); err != nil {
			return report{}, err
		}
	}
	if err := checkSelectedICE(publisher, subscriber); err != nil {
		return report{}, err
	}
	before := received.Load()
	durations := make([]time.Duration, opts.samples)
	for i := range durations {
		id++
		durations[i], err = roundTrip(ctx, publisher.LocalParticipant, replies, opts.timeout, id)
		if err != nil {
			return report{}, fmt.Errorf("sample %d: %w", i+1, err)
		}
		if i+1 < len(durations) {
			if err := pause(ctx, opts.interval); err != nil {
				return report{}, err
			}
		}
	}
	result.AudioPacketsDuringSamples = received.Load() - before
	slices.Sort(durations)
	result.DataRTT = latencyReport{
		Samples: opts.samples, WarmupSamples: opts.warmup, IntervalMS: milliseconds(opts.interval),
		P50MS: nearestRank(durations, 50), P95MS: nearestRank(durations, 95),
	}
	result.Cancel, err = probeCancel(ctx, publisher.LocalParticipant, replies, opts.timeout, id+1)
	if err != nil {
		return report{}, err
	}
	if err := checkSelectedICE(publisher, subscriber); err != nil {
		return report{}, err
	}
	result.AudioPacketsReceived = received.Load()
	return result, context.Cause(ctx)
}

func join(ctx context.Context, room *lksdk.Room, opts options, key, secret, name, identity string) (float64, error) {
	ctx, cancel := context.WithTimeout(ctx, opts.timeout)
	defer cancel()
	connect := []lksdk.ConnectOption{
		lksdk.WithConnectTimeout(opts.timeout),
		lksdk.WithDisableTURN(),
		lksdk.WithDisableRegionDiscovery(),
	}
	if opts.red {
		audio := []livekit.Codec{{Mime: webrtc.MimeTypeOpus}}
		if identity == publisherID {
			audio = append(audio, livekit.Codec{Mime: codecs.RedCodecParameters.MimeType})
		}
		connect = append(connect, lksdk.WithCodecs(audio))
	} else if opts.redEncode {
		var audio []livekit.Codec
		if identity == publisherID {
			audio = []livekit.Codec{{Mime: webrtc.MimeTypeOpus}}
		} else {
			audio = []livekit.Codec{
				{Mime: codecs.RedCodecParameters.MimeType},
				{Mime: webrtc.MimeTypeOpus},
			}
		}
		connect = append(connect, lksdk.WithCodecs(audio))
	}
	start := time.Now()
	err := room.JoinWithContext(ctx, opts.url, lksdk.ConnectInfo{
		APIKey: key, APISecret: secret, RoomName: name, ParticipantIdentity: identity,
	}, connect...)
	if err != nil {
		// A signaling error can include server response text and headers.
		return 0, fmt.Errorf("%s join failed (check loopback RTC configuration and credentials)", identity)
	}
	elapsed := time.Since(start)
	if err := checkICEConfig(room.LocalParticipant.GetPublisherPeerConnection()); err != nil {
		return 0, err
	}
	return milliseconds(elapsed), nil
}

func readAudio(ctx context.Context, stop context.CancelCauseFunc, track *webrtc.TrackRemote, expectRED bool, received *atomic.Uint64, first chan<- time.Time) {
	var sawRedundant bool
	for {
		packet, _, err := track.ReadRTP()
		at := time.Now()
		if err != nil {
			if ctx.Err() == nil {
				stop(errors.New("subscriber RTP read failed"))
			}
			return
		}
		if expectRED {
			if !strings.EqualFold(track.Codec().MimeType, codecs.RedCodecParameters.MimeType) {
				stop(errors.New("subscriber did not negotiate RED"))
				return
			}
			primary, redundantBlocks, ok := parseREDPayload(packet.Payload)
			if !ok || !bytes.Equal(primary, opusSilence) {
				stop(errors.New("subscriber received invalid RED payload"))
				return
			}
			if redundantBlocks > 0 {
				sawRedundant = true
			}
			count := received.Add(1)
			if count == 1 {
				first <- at
			} else if count == 10 && !sawRedundant {
				stop(errors.New("server RED encoder never attached redundant blocks"))
				return
			}
			continue
		}
		if !strings.EqualFold(track.Codec().MimeType, webrtc.MimeTypeOpus) {
			stop(errors.New("subscriber did not negotiate Opus"))
			return
		}
		if !bytes.Equal(packet.Payload, opusSilence) {
			stop(errors.New("subscriber received an unexpected audio payload"))
			return
		}
		if received.Add(1) == 1 {
			first <- at
		}
	}
}

func newAudioTrack(red bool) (webrtc.TrackLocal, func(media.Sample) error, error) {
	if red {
		return newREDTrack()
	}
	track, err := lksdk.NewLocalTrack(webrtc.RTPCodecCapability{
		MimeType: webrtc.MimeTypeOpus, ClockRate: 48000, Channels: 2,
	})
	return track, func(sample media.Sample) error { return track.WriteSample(sample, nil) }, err
}

func sendAudio(ctx context.Context, stop context.CancelCauseFunc, writeSample func(media.Sample) error) {
	ticker := time.NewTicker(frameDuration)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			if err := writeSample(media.Sample{Data: opusSilence, Duration: frameDuration}); err != nil {
				stop(errors.New("publisher audio write failed"))
				return
			}
		}
	}
}

func checkICEConfig(pc *webrtc.PeerConnection) error {
	if pc == nil {
		return errors.New("missing peer connection")
	}
	for _, server := range pc.GetConfiguration().ICEServers {
		for _, value := range server.URLs {
			uri, err := stun.ParseURI(value)
			if err != nil || uri.Host != "127.0.0.1" {
				return errors.New("server advertised non-loopback ICE infrastructure; set rtc.stun_servers to the local RTC port")
			}
		}
	}
	return nil
}

func checkSelectedICE(rooms ...*lksdk.Room) error {
	for _, room := range rooms {
		for _, pc := range []*webrtc.PeerConnection{
			room.LocalParticipant.GetPublisherPeerConnection(),
			room.LocalParticipant.GetSubscriberPeerConnection(),
		} {
			if err := checkICEConfig(pc); err != nil {
				return err
			}
			pair, err := pc.SCTP().Transport().ICETransport().GetSelectedCandidatePair()
			if err != nil || pair == nil {
				return errors.New("missing selected RTC candidate pair")
			}
			remote, err := netip.ParseAddr(pair.Remote.Address)
			if err != nil || remote.Unmap().String() != "127.0.0.1" {
				return errors.New("RTC selected a non-loopback server candidate")
			}
		}
	}
	return nil
}

func waitFor[T any](ctx context.Context, timeout time.Duration, input <-chan T, phase string) (T, error) {
	timer := time.NewTimer(timeout)
	defer timer.Stop()
	var zero T
	select {
	case value := <-input:
		return value, nil
	case <-ctx.Done():
		return zero, context.Cause(ctx)
	case <-timer.C:
		return zero, fmt.Errorf("%s timed out", phase)
	}
}

func pause(ctx context.Context, duration time.Duration) error {
	if duration == 0 {
		return context.Cause(ctx)
	}
	timer := time.NewTimer(duration)
	defer timer.Stop()
	select {
	case <-ctx.Done():
		return context.Cause(ctx)
	case <-timer.C:
		return nil
	}
}

func milliseconds(d time.Duration) float64 {
	return float64(d) / float64(time.Millisecond)
}

func nearestRank(samples []time.Duration, percentile int) float64 {
	index := (len(samples)*percentile + 99) / 100
	return milliseconds(samples[index-1])
}
