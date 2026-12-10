package openflow

import (
	"bytes"
	"testing"
)

// TestMemoryBudget documents and enforces the 16 MiB working-memory ceiling.
// One Reader retains at most a 64 KiB framing buffer plus one multipart
// exchange capped at HardMultipartLimit, regardless of how many fragments are
// injected or whether terminators are ever sent.
func TestMemoryBudget(t *testing.T) {
	if HardMultipartLimit+readBufferMax > 16<<20 {
		t.Fatalf("per-reader peak %d exceeds 16 MiB budget",
			HardMultipartLimit+readBufferMax)
	}

	var b bytes.Buffer
	// Stream thousands of unterminated fragments; only one transaction can be
	// open at a time and it is hard-capped.
	for i := 0; i < 4000; i++ {
		b.Write(wireFrame(Version13, OFPTMultipartReply, 7,
			mpBody(OFPMPFlow, OFPMPFMore, make([]byte, 2048))))
	}
	rd := NewReader(bytes.NewReader(b.Bytes()), WithMaxFragments(8))
	f, err := rd.Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.Err != ErrMPOverflow {
		t.Fatalf("want overflow, got %v", f.Err)
	}
	if rd.mpOpen || rd.mpBody != nil {
		t.Fatal("buffers retained after overflow")
	}
	if cap(rd.buf) > readBufferMax {
		t.Fatalf("read buffer grew past cap: %d", cap(rd.buf))
	}
}

func TestExampleRoundTrip(t *testing.T) {
	var buf bytes.Buffer
	w := NewWriter(&buf)
	match, err := MarshalMatch([]MatchField{
		{Class: OXMClassOpenFlow, Field: 5, Value: []byte{0x08, 0x00}},
	})
	if err != nil {
		t.Fatal(err)
	}
	body := append(make([]byte, 36), match...)
	if err := w.WriteFrame(OFPTFlowMod, 100, body); err != nil {
		t.Fatal(err)
	}

	f, err := NewReader(&chunkReader{data: buf.Bytes(), n: 3}).Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.Type != OFPTFlowMod || f.XID != 100 || f.Err != nil {
		t.Fatalf("round trip failed: type=%d xid=%d err=%v", f.Type, f.XID, f.Err)
	}
}
