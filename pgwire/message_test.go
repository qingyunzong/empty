package pgwire

import (
	"bytes"
	"errors"
	"testing"
)

func bindPayload(t *testing.T, spec BindSpec) []byte {
	t.Helper()
	e := &Encoder{}
	raw, err := e.EncodeBind(spec)
	if err != nil {
		t.Fatal(err)
	}
	return raw[5:]
}

func TestBindCountValidation(t *testing.T) {
	// Well-formed: 2 params, 2 format codes, one NULL and one binary value.
	payload := bindPayload(t, BindSpec{
		Portal:        "",
		Statement:     "s1",
		ParamFormats:  []uint16{0, 1},
		Params:        [][]byte{nil, {1, 2, 3}},
		ResultFormats: []uint16{1},
	})
	msg, err := ParseBind(payload)
	if err != nil {
		t.Fatal(err)
	}
	if msg.Statement != "s1" || len(msg.Params) != 2 {
		t.Fatalf("bad bind: %+v", msg)
	}
	if msg.Params[0].Value != nil {
		t.Fatal("first param must be NULL")
	}
	if !bytes.Equal(msg.Params[1].Value, []byte{1, 2, 3}) || msg.Params[1].Format != 1 {
		t.Fatalf("second param wrong: %+v", msg.Params[1])
	}
	if len(msg.ResultFormat) != 1 || msg.ResultFormat[0] != 1 {
		t.Fatalf("result formats: %v", msg.ResultFormat)
	}

	// Single format code applies to every parameter.
	payload = bindPayload(t, BindSpec{
		ParamFormats: []uint16{1},
		Params:       [][]byte{{9}, {8}, {7}},
	})
	msg, err = ParseBind(payload)
	if err != nil {
		t.Fatal(err)
	}
	for i, p := range msg.Params {
		if p.Format != 1 {
			t.Fatalf("param %d format %d", i, p.Format)
		}
	}

	// Encoder rejects mismatched explicit format counts.
	if _, err := (&Encoder{}).EncodeBind(BindSpec{
		ParamFormats: []uint16{0, 1},
		Params:       [][]byte{{1}},
	}); !errors.Is(err, ErrCountMismatch) {
		t.Fatalf("encoder mismatch: %v", err)
	}

	// Hand-build a Bind payload whose value count (1) disagrees with its
	// format-code count (2). Layout:
	//   portal NUL | stmt NUL | nFormats=2 | fmt0 fmt1 | nValues=1 |
	//   value len=-1 (NULL) | nResults=0
	corrupt := []byte{
		0,                // empty portal
		0,                // empty statement
		0, 2, 0, 0, 0, 1, // 2 format codes
		0, 1, // 1 value -> mismatch
		0xff, 0xff, 0xff, 0xff, // NULL
		0, 0, // 0 result formats
	}
	if _, err := ParseBind(corrupt); !errors.Is(err, ErrCountMismatch) {
		t.Fatalf("decoder mismatch: %v", err)
	}
}

func TestUnterminatedString(t *testing.T) {
	// Query frame whose payload has no NUL terminator.
	payload := []byte("SELECT 1")
	if _, err := ParseQuery(payload); !errors.Is(err, ErrUnterminatedString) {
		t.Fatalf("query: %v", err)
	}

	// Bind payload starting with a portal name that never terminates.
	bad := []byte{'p', 'o', 'r', 't', 'a', 'l'}
	if _, err := ParseBind(bad); !errors.Is(err, ErrUnterminatedString) {
		t.Fatalf("bind unterminated: %v", err)
	}
}

func TestParseExecuteAndStartup(t *testing.T) {
	e := &Encoder{}
	raw, err := e.EncodeParse("p1", "SELECT $1", []uint32{23, 25})
	if err != nil {
		t.Fatal(err)
	}
	pm, err := ParseParse(raw[5:])
	if err != nil {
		t.Fatal(err)
	}
	if pm.Name != "p1" || pm.Query != "SELECT $1" || len(pm.ParamOIDs) != 2 ||
		pm.ParamOIDs[0] != 23 || pm.ParamOIDs[1] != 25 {
		t.Fatalf("parse message: %+v", pm)
	}

	raw, err = e.EncodeExecute("", 500)
	if err != nil {
		t.Fatal(err)
	}
	em, err := ParseExecute(raw[5:])
	if err != nil {
		t.Fatal(err)
	}
	if em.Portal != "" || em.MaxRows != 500 {
		t.Fatalf("execute message: %+v", em)
	}

	// Trailing bytes are rejected rather than silently ignored.
	trailing := append(raw[5:], 0)
	if _, err := ParseExecute(trailing); !errors.Is(err, ErrTrailingBytes) {
		t.Fatalf("trailing: %v", err)
	}
}

func TestReaderOutOfBoundsNoPanic(t *testing.T) {
	r := NewReader([]byte{1, 2})
	_ = r.Byte()
	_ = r.Byte()
	if v := r.Byte(); v != 0 || !errors.Is(r.Err(), ErrOutOfBounds) {
		t.Fatalf("byte after end: v=%d err=%v", v, r.Err())
	}
	if r.Int32() != 0 || !errors.Is(r.Err(), ErrOutOfBounds) {
		t.Fatal("int32 after end should fail")
	}
	if r.Bytes(5) != nil {
		t.Fatal("bytes after end should be nil")
	}
}

func TestEncoderCapacityIsolation(t *testing.T) {
	e := &Encoder{MaxFrameSize: 16}
	big := make([]byte, 32)
	if _, err := e.Labeled(TagQuery, big); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("labeled oversize: %v", err)
	}
	if _, err := e.EncodeQuery("this query is far too long for the limit"); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("builder oversize: %v", err)
	}
	// Encoder still serves in-bound frames.
	raw, err := e.Labeled(TagSync, nil)
	if err != nil || len(raw) != 5 {
		t.Fatalf("encoder not reusable: %v %x", err, raw)
	}
}
