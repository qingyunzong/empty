package ouch

import "testing"

func buildOutboundStream(t *testing.T) []byte {
	t.Helper()
	var stream []byte
	appendMsg := func(msg Message) {
		wire, err := MarshalMessage(PacketSequencedData, msg)
		if err != nil {
			t.Fatalf("marshal: %v", err)
		}
		stream = append(stream, wire...)
	}
	appendMsg(&SystemEvent{Timestamp: 1, EventCode: 'S'})
	appendMsg(&OrderAccepted{Timestamp: 2, UserRefNum: 1, Side: 'B', Quantity: 100, Price: 9, OrderRefNum: 55})
	appendMsg(&OrderExecuted{Timestamp: 3, UserRefNum: 1, Quantity: 40, Price: 9, LiquidityFlag: 'A', MatchNumber: 7})
	appendMsg(&OrderReplaced{Timestamp: 4, UserRefNum: 2, Quantity: 60, Price: 8, OrderRefNum: 56})
	appendMsg(&OrderPriorityUpdate{Timestamp: 5, UserRefNum: 1, Price: 9, Display: 'Y', OrderRefNum: 57})
	appendMsg(&BrokenTrade{Timestamp: 6, MatchNumber: 7, Reason: 'C'})
	appendMsg(&OrderCanceled{Timestamp: 7, UserRefNum: 1, Quantity: 0, CancelCode: 'U'})
	appendMsg(&OrderRejected{Timestamp: 8, UserRefNum: 1, RejectReason: 'T'})
	appendMsg(&OrderModified{Timestamp: 9, UserRefNum: 1, Side: 'S', Quantity: 5})

	// 追加一个非法类型与未对齐残余，验证出站方向拒绝位置确定性。
	bad, _ := MarshalFrame(PacketSequencedData, []byte{'Z'})
	stream = append(stream, bad...)
	return stream
}

func TestOutboundChunkEquivalence(t *testing.T) {
	stream := buildOutboundStream(t)
	baseline := tokenize(t, stream, DirOutbound)

	got := feedChunked(t, stream, DirOutbound, []int{1})
	assertTokens(t, baseline, got)

	for _, size := range []int{2, 3, 5, 7, 13, 64} {
		got := feedChunked(t, stream, DirOutbound, []int{size})
		assertTokens(t, baseline, got)
	}
}
