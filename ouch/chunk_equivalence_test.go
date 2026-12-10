package ouch

import (
	"fmt"
	"math/rand"
	"testing"
)

// eventToken 是事件的可比较摘要，保证不同喂入方式产生完全一致的序列。
type eventToken struct {
	kind       EventKind
	packetType byte
	msgType    byte
	offset     int64
	err        string
	payload    string
}

func tokenize(t *testing.T, data []byte, dir Direction) []eventToken {
	t.Helper()
	d, err := NewDecoder(WithDirection(dir))
	if err != nil {
		t.Fatalf("decoder: %v", err)
	}
	var tokens []eventToken
	d.Feed(data, func(e Event) {
		tok := eventToken{
			kind:       e.Kind,
			packetType: e.Frame.PacketType,
			payload:    string(e.Frame.Payload),
		}
		if e.Message != nil {
			tok.msgType = e.Message.MsgType()
		}
		if e.Reject != nil {
			tok.offset = e.Reject.Offset
			tok.err = e.Reject.Err.Error()
		}
		tokens = append(tokens, tok)
	})
	return tokens
}

func feedChunked(t *testing.T, data []byte, dir Direction, sizes []int) []eventToken {
	t.Helper()
	d, _ := NewDecoder(WithDirection(dir))
	var tokens []eventToken
	pos := 0
	idx := 0
	for pos < len(data) {
		size := sizes[idx%len(sizes)]
		idx++
		if size > len(data)-pos {
			size = len(data) - pos
		}
		d.Feed(data[pos:pos+size], func(e Event) {
			tok := eventToken{kind: e.Kind, packetType: e.Frame.PacketType, payload: string(e.Frame.Payload)}
			if e.Message != nil {
				tok.msgType = e.Message.MsgType()
			}
			if e.Reject != nil {
				tok.offset = e.Reject.Offset
				tok.err = e.Reject.Err.Error()
			}
			tokens = append(tokens, tok)
		})
		pos += size
	}
	return tokens
}

// buildMixedStream 构造同时包含合法帧、各类非法帧与半包粘连的混合字节流。
func buildMixedStream(t *testing.T) []byte {
	t.Helper()
	var stream []byte

	hb, _ := MarshalFrame(PacketHeartbeat, nil)
	enter, _ := MarshalMessage(PacketSequencedData, &EnterOrder{UserRefNum: 1, Side: 'B', Quantity: 10, Price: 100})
	cancel, _ := MarshalMessage(PacketUnsequenced, &CancelOrder{UserRefNum: 1, Quantity: 0})
	stream = append(stream, hb...)
	stream = append(stream, enter...)
	stream = append(stream, cancel...)

	// 非法 OUCH 类型码。
	badMsg, _ := MarshalFrame(PacketSequencedData, []byte{'Z', 1, 2, 3})
	stream = append(stream, badMsg...)

	// 零长度帧。
	stream = append(stream, 0, 0)

	// 最小尺寸不足。
	shortPayload := []byte{MsgEnterOrder, 0, 0}
	shortFrame, _ := MarshalFrame(PacketSequencedData, shortPayload)
	stream = append(stream, shortFrame...)

	// 附录长度声明与残余不一致。
	payload, _ := MarshalPayload(&CancelOrder{UserRefNum: 2, Quantity: 0})
	putU16(payload[len(payload)-2:], 7) // 声明 7 字节但不提供
	mismatch, _ := MarshalFrame(PacketSequencedData, payload)
	stream = append(stream, mismatch...)

	// 非法 Soup 包类型。
	stream = append(stream, 0, 2, '?', 0x11)

	// 截断的 TLV 元素。
	payload2, _ := MarshalPayload(&CancelOrder{UserRefNum: 3, Quantity: 0})
	payload2 = append(payload2, 4, TagFirm, 'X') // 声明 4，实际 3
	putU16(payload2[len(payload2)-5:], 3)
	trunc, _ := MarshalFrame(PacketSequencedData, payload2)
	stream = append(stream, trunc...)

	// 末尾再来一个合法心跳，验证恢复能力。
	stream = append(stream, hb...)
	return stream
}

func TestChunkEquivalenceInbound(t *testing.T) {
	stream := buildMixedStream(t)
	baseline := tokenize(t, stream, DirInbound)

	t.Run("byte_at_a_time", func(t *testing.T) {
		sizes := make([]int, len(stream))
		for i := range sizes {
			sizes[i] = 1
		}
		got := feedChunked(t, stream, DirInbound, []int{1})
		assertTokens(t, baseline, got)
	})

	rng := rand.New(rand.NewSource(42))
	for iter := 0; iter < 20; iter++ {
		sizes := make([]int, 0, 32)
		for range 32 {
			sizes = append(sizes, 1+rng.Intn(7))
		}
		t.Run(fmt.Sprintf("random_%d", iter), func(t *testing.T) {
			got := feedChunked(t, stream, DirInbound, sizes)
			assertTokens(t, baseline, got)
		})
	}

	// 整段喂入也必须一致。
	if got := feedChunked(t, stream, DirInbound, []int{len(stream)}); len(got) != len(baseline) {
		t.Fatalf("whole-feed count mismatch")
	}
}

func assertTokens(t *testing.T, want, got []eventToken) {
	t.Helper()
	if len(want) != len(got) {
		t.Fatalf("event count mismatch: want %d got %d", len(want), len(got))
	}
	for i := range want {
		if want[i] != got[i] {
			t.Fatalf("event %d mismatch:\nwant %+v\n got %+v", i, want[i], got[i])
		}
	}
}

func TestRejectOffsetsDeterministic(t *testing.T) {
	stream := buildMixedStream(t)
	baseline := tokenize(t, stream, DirInbound)
	var rejected []int64
	for _, tok := range baseline {
		if tok.kind == KindReject {
			rejected = append(rejected, tok.offset)
		}
	}
	if len(rejected) < 4 {
		t.Fatalf("expected multiple deterministic rejects, got %v", rejected)
	}
	// 拒绝偏移必须严格递增（每个都定位到各自帧首）。
	for i := 1; i < len(rejected); i++ {
		if rejected[i] <= rejected[i-1] {
			t.Fatalf("reject offsets not strictly increasing: %v", rejected)
		}
	}
}
