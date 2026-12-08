package mqtt5

import "testing"

// TestErrorEquivalenceStreamVsOneShot ensures malformed input yields the
// same precise error code whether it reaches Decode directly or is
// reassembled by StreamDecoder across arbitrary segment boundaries.
func TestErrorEquivalenceStreamVsOneShot(t *testing.T) {
	inputs := [][]byte{
		{0x00, 0x00},                         // reserved packet type
		{0x30, 0x80, 0x00},                   // non-minimal VBI
		{0x30, 0x80, 0x80, 0x80, 0x80, 0x00}, // 5-byte VBI
		{0xC1, 0x00},                         // bad fixed flags
		{0x36, 0x03, 0, 1, 'a'},              // QoS 3
		{0x38, 0x03, 0, 1, 'a'},              // DUP on QoS 0
		{0x30, 0x04, 0, 2, 'a', 0x00},        // NUL in topic
		{0x30, 0x05, 0, 3, 0xED, 0xA0, 0x80}, // surrogate
		pubFrame(0, append(append(strField("a"), 8), 0, 35, 0, 1, 0, 35, 0, 1)),
	}
	for idx, in := range inputs {
		_, _, oneErr := Decode(in)
		if oneErr == nil {
			t.Fatalf("case %d: expected error", idx)
		}
		want := ErrorCode(oneErr)

		for step := 1; step <= len(in); step++ {
			dec := NewStreamDecoder()
			var got Code
			for off := 0; off < len(in); off += step {
				end := off + step
				if end > len(in) {
					end = len(in)
				}
				ferr := dec.Feed(in[off:end])
				if ferr != nil {
					got = ErrorCode(ferr)
					break
				}
				_, err := dec.Next()
				if err != nil && ErrorCode(err) != CodeTruncated {
					got = ErrorCode(err)
					break
				}
			}
			if got == CodeNone {
				t.Fatalf("case %d step %d: no error surfaced", idx, step)
			}
			if got != want {
				t.Fatalf("case %d step %d: stream code %s != oneshot %s", idx, step, got, want)
			}
		}
	}
}
