package ouch

import (
	"errors"
	"math/rand"
	"sync"
	"testing"
)

// TestConcurrentSessions 让多个交易会话各自持有独立 Decoder 并行解码，
// 配合 `go test -race` 验证不存在数据竞争，且每个会话结果与单线程基准一致。
func TestConcurrentSessions(t *testing.T) {
	stream := buildMixedStream(t)
	baseline := tokenize(t, stream, DirInbound)

	const sessions = 32
	var wg sync.WaitGroup
	errCh := make(chan error, sessions)
	for s := 0; s < sessions; s++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(seed))
			d, err := NewDecoder(WithDirection(DirInbound))
			if err != nil {
				errCh <- err
				return
			}
			var got []eventToken
			pos := 0
			for pos < len(stream) {
				size := 1 + rng.Intn(11)
				if size > len(stream)-pos {
					size = len(stream) - pos
				}
				d.Feed(stream[pos:pos+size], func(e Event) {
					tok := eventToken{kind: e.Kind, packetType: e.Frame.PacketType, payload: string(e.Frame.Payload)}
					if e.Message != nil {
						tok.msgType = e.Message.MsgType()
					}
					if e.Reject != nil {
						tok.offset = e.Reject.Offset
						tok.err = e.Reject.Err.Error()
					}
					got = append(got, tok)
				})
				pos += size
			}
			if len(got) != len(baseline) {
				errCh <- errors.New("session event count mismatch")
				return
			}
			for i := range got {
				if got[i] != baseline[i] {
					errCh <- errors.New("session event mismatch")
					return
				}
			}
		}(int64(s) + 1)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatal(err)
		}
	}
}

// TestMemoryBound 验证单会话缓冲永远不超过配置上界，即使面对超大帧与随机分片。
func TestMemoryBound(t *testing.T) {
	const bound = 4096
	d, err := NewDecoder(WithMaxBufferedBytes(bound))
	if err != nil {
		t.Fatalf("config: %v", err)
	}
	huge := []byte{0xff, 0xff, 'S'}
	huge = append(huge, make([]byte, 0xffff-1)...)
	good, _ := MarshalFrame(PacketHeartbeat, nil)
	stream := append(huge, good...)

	rng := rand.New(rand.NewSource(7))
	pos := 0
	for pos < len(stream) {
		size := 1 + rng.Intn(37)
		if size > len(stream)-pos {
			size = len(stream) - pos
		}
		d.Feed(stream[pos:pos+size], func(Event) {})
		if d.BufferedBytes() > bound {
			t.Fatalf("buffered %d exceeds bound %d", d.BufferedBytes(), bound)
		}
		pos += size
	}
	if d.BufferedBytes() != 0 {
		t.Fatalf("carry not drained: %d", d.BufferedBytes())
	}
}

// TestRandomGarbageNoPanic 向解码器灌入大量随机字节，确保任何输入都不会 panic。
func TestRandomGarbageNoPanic(t *testing.T) {
	rng := rand.New(rand.NewSource(99))
	d, _ := NewDecoder(WithDirection(DirInbound))
	for round := 0; round < 200; round++ {
		n := 1 + rng.Intn(128)
		buf := make([]byte, n)
		rng.Read(buf)
		d.Feed(buf, func(Event) {})
	}
	// 出站方向同样验证。
	d2, _ := NewDecoder(WithDirection(DirOutbound))
	for round := 0; round < 200; round++ {
		n := 1 + rng.Intn(128)
		buf := make([]byte, n)
		rng.Read(buf)
		d2.Feed(buf, func(Event) {})
	}
}

// TestAllowedTags 验证标签白名单生效。
func TestAllowedTags(t *testing.T) {
	payload, _ := MarshalPayload(&CancelOrder{
		UserRefNum: 1,
		ExtBlock:   ExtBlock{Extensions: []Extension{{Tag: TagPostOnly, Value: []byte{'Y'}}}},
	})
	wire, _ := MarshalFrame(PacketSequencedData, payload)

	d, _ := NewDecoder(WithDirection(DirInbound), WithAllowedTags(TagFirm))
	if !rejectIs(feedAll(t, d, wire), ErrUnknownMessageType) {
		t.Fatalf("tag outside allowlist must be rejected")
	}

	d2, _ := NewDecoder(WithDirection(DirInbound), WithAllowedTags(TagPostOnly))
	events := feedAll(t, d2, wire)
	if len(events) != 1 || events[0].Kind != KindMessage {
		t.Fatalf("allowed tag should decode, got %+v", events)
	}
}
