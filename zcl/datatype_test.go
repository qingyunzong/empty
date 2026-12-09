package zcl

import (
	"errors"
	"math"
	"reflect"
	"testing"
)

func roundtripValue(t *testing.T, typ DataType, value any) {
	t.Helper()
	w := NewWriter(0)
	if err := EncodeValue(w, typ, value); err != nil {
		t.Fatalf("encode type 0x%02x: %v", typ, err)
	}
	raw := w.Bytes()
	got, err := DecodeValue(NewReader(raw), typ)
	if err != nil {
		t.Fatalf("decode type 0x%02x: %v", typ, err)
	}
	if !valueEqual(got, value) {
		t.Fatalf("type 0x%02x roundtrip: got %#v, want %#v", typ, got, value)
	}
	// Re-encoding the decoded value must reproduce identical bytes.
	w2 := NewWriter(0)
	if err := EncodeValue(w2, typ, got); err != nil {
		t.Fatalf("re-encode type 0x%02x: %v", typ, err)
	}
	if !bytesEqual(w2.Bytes(), raw) {
		t.Fatalf("type 0x%02x not byte-stable", typ)
	}
}

func TestFixedTypeRoundtrips(t *testing.T) {
	roundtripValue(t, TypeNoData, nil)
	roundtripValue(t, TypeBoolean, true)
	roundtripValue(t, TypeBoolean, false)
	roundtripValue(t, TypeUint8, uint64(0xff))
	roundtripValue(t, TypeUint16, uint64(0x1234))
	roundtripValue(t, TypeUint24, uint64(0x123456))
	roundtripValue(t, TypeUint32, uint64(0x11223344))
	roundtripValue(t, TypeUint48, uint64(0x112233445566))
	roundtripValue(t, TypeUint64, uint64(0x1122334455667788))
	roundtripValue(t, TypeData40, uint64(0x1122334455))
	roundtripValue(t, TypeBitmap56, uint64(0xabcdef012345))
	roundtripValue(t, TypeInt8, int64(-128))
	roundtripValue(t, TypeInt16, int64(-1))
	roundtripValue(t, TypeInt32, int64(math.MinInt32))
	roundtripValue(t, TypeInt64, int64(math.MinInt64))
	roundtripValue(t, TypeInt64, int64(math.MaxInt64))
	roundtripValue(t, TypeEnum8, uint64(7))
	roundtripValue(t, TypeEnum16, uint64(0x0102))
	roundtripValue(t, TypeFloat32, float32(3.14159))
	roundtripValue(t, TypeFloat64, float64(-2.71828))
	roundtripValue(t, TypeFloat16, FromFloat32(1.5))
	roundtripValue(t, TypeTimeOfDay, TimeOfDay{Hour: 12, Minute: 30, Second: 59, Hundredths: 9})
	roundtripValue(t, TypeDate, Date{Year: 121, Month: 12, DayOfMonth: 10, DayOfWeek: 4})
	roundtripValue(t, TypeUTCTime, uint32(0xdeadbeef))
	roundtripValue(t, TypeBACnetOID, uint32(42))
	roundtripValue(t, TypeClusterID, uint16(0x0006))
	roundtripValue(t, TypeAttributeID, uint16(0x0010))
	roundtripValue(t, TypeIEEEAddress, IEEEAddress{1, 2, 3, 4, 5, 6, 7, 8})
	roundtripValue(t, TypeKey128, Key128{0: 0xaa, 15: 0xbb})
}

func TestStringRoundtrips(t *testing.T) {
	roundtripValue(t, TypeOctetString, OctetString{Data: []byte{1, 2, 3, 4}})
	roundtripValue(t, TypeOctetString, OctetString{Data: []byte{}})
	roundtripValue(t, TypeOctetString, OctetString{Invalid: true})
	roundtripValue(t, TypeCharString, CharString{Data: "hello"})
	roundtripValue(t, TypeCharString, CharString{Data: ""})
	roundtripValue(t, TypeCharString, CharString{Invalid: true})
	roundtripValue(t, TypeLongOctetString, OctetString{Data: make([]byte, 300)})
	roundtripValue(t, TypeLongCharString, CharString{Data: string(make([]byte, 300))})
	roundtripValue(t, TypeLongCharString, CharString{Invalid: true})
}

func TestCompositeRoundtrips(t *testing.T) {
	arr := Composite{
		ElementType: TypeUint16,
		Members: []Element{
			{Type: TypeUint16, Value: uint64(1)},
			{Type: TypeUint16, Value: uint64(65535)},
		},
	}
	roundtripValue(t, TypeArray, arr)

	structure := Composite{
		Members: []Element{
			{Type: TypeUint8, Value: uint64(9)},
			{Type: TypeCharString, Value: CharString{Data: "x"}},
			{Type: TypeBoolean, Value: true},
		},
	}
	roundtripValue(t, TypeStructure, structure)
	roundtripValue(t, TypeSet, structure)
	roundtripValue(t, TypeBag, structure)

	nested := Composite{
		ElementType: TypeArray,
		Members: []Element{
			{Type: TypeArray, Value: Composite{
				ElementType: TypeUint8,
				Members:     []Element{{Type: TypeUint8, Value: uint64(1)}},
			}},
		},
	}
	roundtripValue(t, TypeArray, nested)
}

func TestBooleanRejectsOutOfRange(t *testing.T) {
	// Frame control-like raw boolean byte of 0x02 must be rejected.
	r := NewReader([]byte{0x02})
	if _, err := DecodeValue(r, TypeBoolean); !errors.Is(err, ErrBoolValue) {
		t.Fatalf("boolean 0x02: want ErrBoolValue, got %v", err)
	}
}

func TestUnknownTypeRejected(t *testing.T) {
	if _, err := DecodeValue(NewReader([]byte{0}), DataType(0x77)); !errors.Is(err, ErrUnknownType) {
		t.Fatalf("unknown type: want ErrUnknownType, got %v", err)
	}
}

func TestLengthMismatchRejected(t *testing.T) {
	// Octet string claims 5 bytes but only 2 follow.
	r := NewReader([]byte{5, 'a', 'b'})
	if _, err := DecodeValue(r, TypeOctetString); !errors.Is(err, ErrTruncated) {
		t.Fatalf("short octet string: want ErrTruncated, got %v", err)
	}
	// Long string claims 0x0100 bytes but none follow.
	r2 := NewReader([]byte{0x00, 0x01})
	if _, err := DecodeValue(r2, TypeLongOctetString); !errors.Is(err, ErrTruncated) {
		t.Fatalf("long octet string: want ErrTruncated, got %v", err)
	}
}

func TestTruncationPerFixedType(t *testing.T) {
	for typ := DataType(0); typ < 0xf2; typ++ {
		n, ok := typ.FixedSize()
		if !ok || n == 0 {
			continue
		}
		// Every strict prefix of a full-width value must report truncation.
		for short := 0; short < n; short++ {
			buf := make([]byte, short)
			if _, err := DecodeValue(NewReader(buf), typ); !errors.Is(err, ErrTruncated) {
				t.Fatalf("type 0x%02x with %d/%d bytes: want ErrTruncated, got %v",
					typ, short, n, err)
			}
		}
	}
}

func TestEncodeRangeAndKindErrors(t *testing.T) {
	w := NewWriter(0)
	if err := EncodeValue(w, TypeUint8, uint64(256)); !errors.Is(err, ErrValue) {
		t.Fatalf("uint8 overflow: want ErrValue, got %v", err)
	}
	if err := EncodeValue(w, TypeInt8, int64(128)); !errors.Is(err, ErrValue) {
		t.Fatalf("int8 overflow: want ErrValue, got %v", err)
	}
	if err := EncodeValue(w, TypeUint16, int64(1)); !errors.Is(err, ErrValue) {
		t.Fatalf("wrong kind: want ErrValue, got %v", err)
	}
	if err := EncodeValue(w, TypeBoolean, 1); !errors.Is(err, ErrValue) {
		t.Fatalf("bool kind: want ErrValue, got %v", err)
	}
}

func TestDiscreteClassification(t *testing.T) {
	discrete := []DataType{TypeNoData, TypeData8, TypeData64, TypeBoolean,
		TypeBitmap8, TypeBitmap64, TypeEnum8, TypeEnum16}
	for _, d := range discrete {
		if !d.IsDiscrete() {
			t.Errorf("type 0x%02x should be discrete", d)
		}
	}
	analog := []DataType{TypeUint8, TypeInt16, TypeFloat32, TypeCharString, TypeArray}
	for _, a := range analog {
		if a.IsDiscrete() {
			t.Errorf("type 0x%02x should not be discrete", a)
		}
	}
}

func bytesEqual(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

func valueEqual(a, b any) bool {
	return reflect.DeepEqual(a, b)
}
