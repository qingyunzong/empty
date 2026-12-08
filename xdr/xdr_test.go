package xdr_test

import (
	"bytes"
	"errors"
	"math"
	"testing"

	"prescreen.local/ps-ffec415cd7/xdr"
)

func TestPrimitivesRoundTrip(t *testing.T) {
	writer := xdr.NewWriter()
	writer.WriteUint32(0x01020304)
	writer.WriteInt32(-2)
	writer.WriteUint64(0x0102030405060708)
	writer.WriteInt64(-3)
	writer.WriteBool(true)
	writer.WriteBool(false)
	if err := writer.WriteString("hello-xdr"); err != nil {
		t.Fatal(err)
	}
	if err := writer.WriteOpaque([]byte{9, 8, 7}); err != nil {
		t.Fatal(err)
	}
	writer.WriteFixedOpaque([]byte{1, 2, 3})

	reader := xdr.NewReader(writer.Bytes())
	if value, err := reader.ReadUint32(); err != nil || value != 0x01020304 {
		t.Fatalf("uint32 = %d, %v", value, err)
	}
	if value, err := reader.ReadInt32(); err != nil || value != -2 {
		t.Fatalf("int32 = %d, %v", value, err)
	}
	if value, err := reader.ReadUint64(); err != nil || value != 0x0102030405060708 {
		t.Fatalf("uint64 = %x, %v", value, err)
	}
	if value, err := reader.ReadInt64(); err != nil || value != -3 {
		t.Fatalf("int64 = %d, %v", value, err)
	}
	if value, err := reader.ReadBool(); err != nil || !value {
		t.Fatalf("true bool = %v, %v", value, err)
	}
	if value, err := reader.ReadBool(); err != nil || value {
		t.Fatalf("false bool = %v, %v", value, err)
	}
	if value, err := reader.ReadString(); err != nil || value != "hello-xdr" {
		t.Fatalf("string = %q, %v", value, err)
	}
	if value, err := reader.ReadOpaque(); err != nil || !bytes.Equal(value, []byte{9, 8, 7}) {
		t.Fatalf("opaque = %v, %v", value, err)
	}
	if value, err := reader.ReadFixedOpaque(3); err != nil || !bytes.Equal(value, []byte{1, 2, 3}) {
		t.Fatalf("fixed opaque = %v, %v", value, err)
	}
	if reader.Remaining() != 0 {
		t.Fatalf("remaining = %d", reader.Remaining())
	}
}

func TestPaddingIsZeroAndValidated(t *testing.T) {
	writer := xdr.NewWriter()
	if err := writer.WriteOpaque([]byte("A")); err != nil {
		t.Fatal(err)
	}
	if len(writer.Bytes()) != 8 {
		t.Fatalf("encoded length = %d, want 8", len(writer.Bytes()))
	}
	if writer.Bytes()[7] != 0 {
		t.Fatalf("padding byte = %#x, want zero", writer.Bytes()[7])
	}

	bad := xdr.NewWriter()
	bad.WriteUint32(1)
	bad.AppendRaw([]byte{'A', 1, 0, 0})
	reader := xdr.NewReader(bad.Bytes())
	if _, err := reader.ReadOpaque(); !errors.Is(err, xdr.ErrNonZeroPadding) {
		t.Fatalf("error = %v, want ErrNonZeroPadding", err)
	}
}

func TestInvalidBooleanRejected(t *testing.T) {
	reader := xdr.NewReader([]byte{0, 0, 0, 2})
	if _, err := reader.ReadBool(); !errors.Is(err, xdr.ErrBoolean) {
		t.Fatalf("error = %v, want ErrBoolean", err)
	}
}

func TestHugeOpaqueLengthDoesNotAllocateForLength(t *testing.T) {
	malicious := []byte{0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00}
	allocs := testing.AllocsPerRun(100, func() {
		reader := xdr.NewReader(malicious)
		_, err := reader.ReadOpaque()
		if !errors.Is(err, xdr.ErrTruncated) {
			t.Errorf("error = %v, want ErrTruncated", err)
		}
	})
	if allocs > 8 {
		t.Fatalf("AllocPerRun = %.2f, expected O(1) small bound", allocs)
	}
}

func TestHugeArrayCountRejectedBeforeAllocation(t *testing.T) {
	malicious := []byte{0xff, 0xff, 0xff, 0xff}
	allocs := testing.AllocsPerRun(100, func() {
		reader := xdr.NewReader(malicious)
		_, err := reader.ReadUint32Array(64)
		if !errors.Is(err, xdr.ErrArrayLimit) {
			t.Errorf("error = %v, want ErrArrayLimit", err)
		}
	})
	if allocs > 8 {
		t.Fatalf("AllocPerRun = %.2f, expected O(1) small bound", allocs)
	}
}

func TestWriterRejectsUnrepresentableLength(t *testing.T) {
	writer := xdr.NewWriter()
	if err := writer.WriteLength(math.MaxUint32 + 1); err == nil {
		t.Fatal("expected length error")
	}
}

func FuzzOpaqueReader(f *testing.F) {
	f.Add([]byte{0, 0, 0, 0})
	f.Add([]byte{0, 0, 0, 1, 'x', 0, 0, 0})
	f.Add([]byte{0xff, 0xff, 0xff, 0xff})
	f.Fuzz(func(t *testing.T, data []byte) {
		reader := xdr.NewReader(data)
		value, err := reader.ReadOpaque()
		if err != nil {
			return
		}
		encoded := xdr.NewWriter()
		if err := encoded.WriteOpaque(value); err != nil {
			t.Fatal(err)
		}
		again := xdr.NewReader(encoded.Bytes())
		decoded, err := again.ReadOpaque()
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(value, decoded) {
			t.Fatal("opaque round trip changed bytes")
		}
	})
}
