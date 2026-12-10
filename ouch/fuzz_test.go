package ouch

import "testing"

// FuzzDecoderNoPanic 向解码器灌入任意随机字节，确保永不 panic，
// 且逐字节喂入与整段喂入产生的事件类别与拒绝偏移完全一致。
func FuzzDecoderNoPanic(f *testing.F) {
	seeds := [][]byte{
		{0, 1, 'H'},
		{0, 0},
		{0, 3, 'S', 'O', 0},
		{0xff, 0xff},
		{0, 2, '?', 0x11},
	}
	for _, s := range seeds {
		f.Add(s)
	}
	f.Fuzz(func(t *testing.T, data []byte) {
		whole := collectEvents(t, data, false)
		stepwise := collectEvents(t, data, true)
		if len(whole) != len(stepwise) {
			t.Fatalf("event count mismatch: whole=%d step=%d", len(whole), len(stepwise))
		}
		for i := range whole {
			if whole[i] != stepwise[i] {
				t.Fatalf("event %d mismatch:\nwhole=%+v\nstep =%+v", i, whole[i], stepwise[i])
			}
		}
	})
}

type fuzzToken struct {
	kind   EventKind
	offset int64
	err    string
	pt     byte
}

func collectEvents(t *testing.T, data []byte, byteWise bool) []fuzzToken {
	t.Helper()
	d, err := NewDecoder(WithDirection(DirInbound))
	if err != nil {
		t.Fatal(err)
	}
	var tokens []fuzzToken
	record := func(e Event) {
		tok := fuzzToken{kind: e.Kind, pt: e.Frame.PacketType}
		if e.Reject != nil {
			tok.offset = e.Reject.Offset
			tok.err = e.Reject.Err.Error()
		}
		tokens = append(tokens, tok)
	}
	if !byteWise {
		d.Feed(data, record)
		return tokens
	}
	for i := range data {
		d.Feed(data[i:i+1], record)
	}
	return tokens
}
