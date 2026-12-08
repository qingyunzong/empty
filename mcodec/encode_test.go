package mcodec

import (
	"bytes"
	"encoding/binary"
	"testing"
)

func TestEncodeBinaryRoundTrip(t *testing.T) {
	src := &BinaryFrame{
		Kind: KindRequest, Opcode: OpGetKQ, VBucketID: 3, Opaque: 11,
		CAS: 99, Extras: []byte{1, 2}, Key: []byte("k"), Value: []byte("v"),
	}
	wire, err := EncodeBinary(src, 0)
	if err != nil {
		t.Fatal(err)
	}
	d := NewDecoder(Config{})
	frames := drain(t, d, wire, 2)
	got := frames[0].Binary
	if got.Opcode != src.Opcode || got.VBucketID != 3 || got.Opaque != 11 || got.CAS != 99 {
		t.Fatalf("header mismatch %+v", got)
	}
	if !bytes.Equal(got.Extras, src.Extras) || !bytes.Equal(got.Key, src.Key) || !bytes.Equal(got.Value, src.Value) {
		t.Fatalf("body mismatch")
	}

	// Frame limit enforcement on encode.
	big := &BinaryFrame{Kind: KindResponse, Value: make([]byte, 1024)}
	if _, err := EncodeBinary(big, 512); err != ErrFrameTooLarge {
		t.Fatalf("got %v", err)
	}
}

func TestEncodeMetaRoundTrip(t *testing.T) {
	m, err := MetaRequest("ms", "cache:key", []string{"q", "O4", "T"}, []byte("payload"))
	if err != nil {
		t.Fatal(err)
	}
	wire, err := EncodeMeta(m, 0)
	if err != nil {
		t.Fatal(err)
	}
	want := []byte("ms cache:key 7 q O4 T\r\npayload\r\n")
	if !bytes.Equal(wire, want) {
		t.Fatalf("wire=%q want=%q", wire, want)
	}
	d := NewDecoder(Config{})
	frames := drain(t, d, wire, 3)
	got := frames[0].Meta
	if string(got.Key) != "cache:key" || string(got.Value) != "payload" {
		t.Fatalf("meta mismatch %+v", got)
	}

	resp, err := MetaResponse("VA", [][]byte{[]byte("7")}, []string{"v7", "k"}, []byte("payload"))
	if err != nil {
		t.Fatal(err)
	}
	rwire, err := EncodeMeta(resp, 0)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.HasSuffix(rwire, []byte("payload\r\n")) || !bytes.HasPrefix(rwire, []byte("VA 7 ")) {
		t.Fatalf("response wire=%q", rwire)
	}
}

func TestEncodeFrameDispatch(t *testing.T) {
	f := &Frame{Protocol: ProtocolBinary, Binary: &BinaryFrame{Kind: KindRequest, Opcode: OpNoop}}
	wire, err := EncodeFrame(f, 0)
	if err != nil || len(wire) != binaryHeaderLen {
		t.Fatalf("wire len=%d err=%v", len(wire), err)
	}
}

// referenceBinary is an independent naive parser used to assert equivalence.
func referenceBinary(wire []byte) ([]BinaryFrame, error) {
	var out []BinaryFrame
	pos := 0
	for pos < len(wire) {
		if len(wire)-pos < binaryHeaderLen {
			return nil, ErrTruncated
		}
		h := wire[pos:]
		bodyLen := int(binary.BigEndian.Uint32(h[8:12]))
		total := binaryHeaderLen + bodyLen
		if len(wire)-pos < total {
			return nil, ErrTruncated
		}
		kl := int(binary.BigEndian.Uint16(h[2:4]))
		el := int(h[4])
		if el+kl > bodyLen {
			return nil, ErrBinaryBodyUnderflow
		}
		body := h[binaryHeaderLen:total]
		out = append(out, BinaryFrame{
			Magic: h[0], Opcode: h[1], KeyLength: uint16(kl),
			ExtrasLength: uint8(el), DataType: h[5],
			Extras: append([]byte(nil), body[:el]...),
			Key:    append([]byte(nil), body[el:el+kl]...),
			Value:  append([]byte(nil), body[el+kl:bodyLen]...),
			Raw:    append([]byte(nil), h[:total]...),
		})
		pos += total
	}
	return out, nil
}

func TestReferenceEquivalenceBinary(t *testing.T) {
	var wire []byte
	for i := 0; i < 200; i++ {
		extras := []byte{byte(i), byte(i + 1)}
		key := []byte{'k', byte('a' + i%26)}
		value := []byte{'v', byte('0' + i%10)}
		wire = append(wire, buildBinaryFrame(t, 0x80, byte(uint8(OpGet)+uint8(i%5)), 0, uint32(i), uint64(i), extras, key, value)...)
	}
	ref, err := referenceBinary(wire)
	if err != nil {
		t.Fatal(err)
	}
	d := NewDecoder(Config{MaxFrameSize: 1 << 20})
	got := drain(t, d, wire, 7)
	if len(got) != len(ref) {
		t.Fatalf("count %d vs %d", len(got), len(ref))
	}
	for i := range ref {
		b := got[i].Binary
		if !bytes.Equal(b.Raw, ref[i].Raw) ||
			!bytes.Equal(b.Extras, ref[i].Extras) ||
			!bytes.Equal(b.Key, ref[i].Key) ||
			!bytes.Equal(b.Value, ref[i].Value) ||
			b.Opcode != ref[i].Opcode {
			t.Fatalf("frame %d divergence", i)
		}
	}
}
