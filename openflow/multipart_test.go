package openflow

import (
	"bytes"
	"io"
	"net"
	"sync"
	"testing"
)

func mpFrames(typ uint8, xid uint32, selector uint16, payloads [][]byte, lastFlags uint16) [][]byte {
	var out [][]byte
	for i, p := range payloads {
		flags := OFPMPFMore
		if i == len(payloads)-1 {
			flags = lastFlags
		}
		out = append(out, wireFrame(Version13, typ, xid, mpBody(selector, flags, p)))
	}
	return out
}

func TestMultipartReassembly(t *testing.T) {
	parts := [][]byte{{1, 2, 3}, {4, 5}, {6, 7, 8, 9}}
	frames := mpFrames(OFPTMultipartReply, 55, OFPMPFlow, parts, 0)
	var stream bytes.Buffer
	for _, fr := range frames {
		stream.Write(fr)
	}

	rd := NewReader(&chunkReader{data: stream.Bytes(), n: 3})
	f, err := rd.Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.MP == nil || f.MP.Fragments != 3 || f.MP.MPType != OFPMPFlow || f.MP.Flags != 0 {
		t.Fatalf("bad multipart meta: %+v", f.MP)
	}
	want := mpBody(OFPMPFlow, 0, bytes.Join(parts, nil))
	if !bytes.Equal(f.Body, want) {
		t.Fatalf("reassembled body mismatch:\n got %v\nwant %v", f.Body, want)
	}
	if f.XID != 55 {
		t.Fatalf("xid lost: %d", f.XID)
	}
	if _, err := rd.Next(); err != io.EOF {
		t.Fatalf("want EOF, got %v", err)
	}
}

func TestMultipartSinglePart(t *testing.T) {
	stream := wireFrame(Version13, OFPTMultipartRequest, 9,
		mpBody(OFPMPFlow, 0, []byte{0xde, 0xad}))
	f, err := NewReader(bytes.NewReader(stream)).Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.MP == nil || f.MP.Fragments != 1 {
		t.Fatalf("want single-part multipart, got %+v", f.MP)
	}
}

func TestMultipartCrossXIDReorder(t *testing.T) {
	var b bytes.Buffer
	b.Write(wireFrame(Version13, OFPTMultipartReply, 1, mpBody(OFPMPFlow, OFPMPFMore, []byte{1})))
	b.Write(wireFrame(Version13, OFPTMultipartReply, 2, mpBody(OFPMPFlow, OFPMPFMore, []byte{2})))
	b.Write(wireFrame(Version13, OFPTFlowMod, 3, flowModBody(oxmMatch())))

	rd := NewReader(bytes.NewReader(b.Bytes()))
	f1, err := rd.Next()
	if err != nil {
		t.Fatal(err)
	}
	if f1.Err != ErrMPReorder || f1.XID != 2 {
		t.Fatalf("want reorder error on xid 2, got err=%v xid=%d", f1.Err, f1.XID)
	}

	f2, err := rd.Next()
	if err != nil {
		t.Fatal(err)
	}
	if f2.Type != OFPTFlowMod || f2.Err != nil {
		t.Fatalf("state must reset after reorder: type=%d err=%v", f2.Type, f2.Err)
	}
}

func TestMultipartNonMPInterjection(t *testing.T) {
	var b bytes.Buffer
	b.Write(wireFrame(Version13, OFPTMultipartReply, 1, mpBody(OFPMPFlow, OFPMPFMore, []byte{1})))
	b.Write(wireFrame(Version13, 3, 7, []byte("echo")))

	rd := NewReader(bytes.NewReader(b.Bytes()))
	f, err := rd.Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.Err != ErrMPReorder {
		t.Fatalf("want ErrMPReorder, got %v", f.Err)
	}
}

func TestMultipartMissingTerminator(t *testing.T) {
	var b bytes.Buffer
	b.Write(wireFrame(Version13, OFPTMultipartReply, 1, mpBody(OFPMPFlow, OFPMPFMore, []byte{1})))

	rd := NewReader(bytes.NewReader(b.Bytes()))
	if _, err := rd.Next(); err != ErrTruncated {
		t.Fatalf("want ErrTruncated, got %v", err)
	}
}

func TestMultipartReservedFlags(t *testing.T) {
	stream := wireFrame(Version13, OFPTMultipartReply, 1, mpBody(OFPMPFlow, 0xfffe, []byte{1}))
	f, err := NewReader(bytes.NewReader(stream)).Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.Err != ErrMPFlags {
		t.Fatalf("want ErrMPFlags, got %v", f.Err)
	}
}

func TestMultipartShortBody(t *testing.T) {
	stream := wireFrame(Version13, OFPTMultipartReply, 1, []byte{0, 0, 0, 1, 0, 0, 0})
	f, err := NewReader(bytes.NewReader(stream)).Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.Err != ErrMPBody {
		t.Fatalf("want ErrMPBody, got %v", f.Err)
	}
}

func TestMultipartFragmentCap(t *testing.T) {
	var b bytes.Buffer
	for i := 0; i < 12; i++ {
		b.Write(wireFrame(Version13, OFPTMultipartReply, 1,
			mpBody(OFPMPFlow, OFPMPFMore, []byte{byte(i)})))
	}
	rd := NewReader(bytes.NewReader(b.Bytes()), WithMaxFragments(10))
	f, err := rd.Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.Err != ErrMPOverflow {
		t.Fatalf("want ErrMPOverflow at cap, got %v", f.Err)
	}
	if rd.mpOpen {
		t.Fatal("leaked multipart state after overflow")
	}
}

func TestMultipartByteCap(t *testing.T) {
	var b bytes.Buffer
	b.Write(wireFrame(Version13, OFPTMultipartReply, 1,
		mpBody(OFPMPFlow, OFPMPFMore, make([]byte, 2000))))
	b.Write(wireFrame(Version13, OFPTMultipartReply, 1,
		mpBody(OFPMPFlow, 0, make([]byte, 2000))))

	rd := NewReader(bytes.NewReader(b.Bytes()), WithMaxMultipartBytes(3000))
	f, err := rd.Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.Err != ErrMPOverflow {
		t.Fatalf("want ErrMPOverflow, got %v", f.Err)
	}
	if rd.mpOpen || rd.mpBody != nil {
		t.Fatal("reassembly buffer leaked past byte cap")
	}
}

func TestMultipartWriterRoundTrip(t *testing.T) {
	var b bytes.Buffer
	w := NewWriter(&b)
	mw, err := NewMultipartWriter(w, OFPTMultipartReply, 42, OFPMPFlow)
	if err != nil {
		t.Fatal(err)
	}
	parts := [][]byte{make([]byte, 100), make([]byte, 250), {9}}
	for i, p := range parts {
		if err := mw.WritePart(p, i == len(parts)-1); err != nil {
			t.Fatal(err)
		}
	}

	f, err := NewReader(&chunkReader{data: b.Bytes(), n: 7}).Next()
	if err != nil {
		t.Fatal(err)
	}
	if f.MP == nil || f.MP.Fragments != 3 || f.XID != 42 {
		t.Fatalf("round trip failed: %+v", f.MP)
	}
	want := mpBody(OFPMPFlow, 0, bytes.Join(parts, nil))
	if !bytes.Equal(f.Body, want) {
		t.Fatal("round trip body mismatch")
	}
}

func TestMarshalMatchRoundTrip(t *testing.T) {
	fields := []MatchField{
		{Class: OXMClassOpenFlow, Field: 0, Value: []byte{1, 2, 3, 4}},
		{Class: OXMClassOpenFlow, Field: 11, Value: []byte{10, 0, 0, 1}, Mask: []byte{255, 255, 255, 0}},
		{Class: OXMClassOpenFlow, Field: 22, Value: []byte{192, 168, 0, 1}, Mask: []byte{255, 255, 255, 0}},
	}
	match, err := MarshalMatch(fields)
	if err != nil {
		t.Fatal(err)
	}
	if len(match)%8 != 0 {
		t.Fatal("match not 8-byte aligned")
	}
	oxms, err := ParseOXM(match)
	if err != nil {
		t.Fatalf("reparse: %v", err)
	}
	if len(oxms) != 3 || !oxms[1].HasMask || !bytes.Equal(oxms[1].Mask, fields[1].Mask) {
		t.Fatalf("decoded OXM mismatch: %+v", oxms)
	}
}

func TestConcurrentReaders(t *testing.T) {
	stream := sampleStream()
	const goroutines = 32
	var wg sync.WaitGroup
	wg.Add(goroutines)
	for g := 0; g < goroutines; g++ {
		go func(seed int64) {
			defer wg.Done()
			server, client := net.Pipe()
			done := make(chan struct{})
			go func() {
				defer server.Close()
				defer close(done)
				_, _ = server.Write(stream)
			}()
			rd := NewReader(client)
			n := 0
			for {
				f, err := rd.Next()
				if err == io.EOF {
					break
				}
				if err != nil {
					t.Errorf("reader: %v", err)
					break
				}
				f.Release()
				n++
			}
			_ = client.Close()
			<-done
			if n != 5 {
				t.Errorf("want 5 frames, got %d", n)
			}
		}(int64(g))
	}
	wg.Wait()
}

func TestReaderReset(t *testing.T) {
	rd := NewReader(bytes.NewReader(nil))
	rd.mpOpen = true
	rd.mpType = OFPTMultipartReply
	rd.mpXID = 1
	rd.mpBody = make([]byte, 16)
	if !rd.mpOpen {
		t.Fatal("expected open multipart")
	}
	rd.Reset(bytes.NewReader(wireFrame(Version13, 0, 2, nil)))
	if rd.mpOpen || rd.mpBody != nil {
		t.Fatal("Reset did not release multipart state")
	}
	f, err := rd.Next()
	if err != nil || f.XID != 2 {
		t.Fatalf("post-reset read failed: %v", err)
	}
}

func BenchmarkReader(b *testing.B) {
	frame := wireFrame(Version13, 0, 1, make([]byte, 64))
	stream := bytes.Repeat(frame, b.N)
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	rd := NewReader(bytes.NewReader(stream))
	for i := 0; i < b.N; i++ {
		f, err := rd.Next()
		if err != nil {
			b.Fatal(err)
		}
		if f.Type != 0 {
			b.Fatal("bad frame")
		}
	}
}

func BenchmarkReaderSplit(b *testing.B) {
	frame := wireFrame(Version13, 0, 1, make([]byte, 64))
	stream := bytes.Repeat(frame, b.N)
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	rd := NewReader(&chunkReader{data: stream, n: 4096})
	for i := 0; i < b.N; i++ {
		f, err := rd.Next()
		if err != nil {
			b.Fatal(err)
		}
		if f.Type != 0 {
			b.Fatal("bad frame")
		}
	}
}
