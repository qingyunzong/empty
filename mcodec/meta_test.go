package mcodec

import (
	"bytes"
	"errors"
	"testing"
)

func TestMetaRequestDecode(t *testing.T) {
	wire := []byte("mg hello k v30 t100 O7 q\r\n")
	d := NewDecoder(Config{})
	frames := drain(t, d, wire, 2)
	if len(frames) != 1 {
		t.Fatalf("frames=%d", len(frames))
	}
	m := frames[0].Meta
	if m.Kind != KindRequest || string(m.Command) != "mg" || string(m.Key) != "hello" {
		t.Fatalf("meta header: %+v", m)
	}
	if len(m.Flags) != 5 {
		t.Fatalf("flags=%d want 5", len(m.Flags))
	}
	if tok, ok := m.Flag('O'); !ok || string(tok.Value) != "7" {
		t.Fatalf("opaque flag: %+v %v", tok, ok)
	}
	tok, _ := m.Flag('t')
	if v, err := tok.Int(); err != nil || v != 100 {
		t.Fatalf("ttl parse: %d %v", v, err)
	}
	if tok := m.Flags[1]; tok.Flag != 'v' || tok.Arity != ArityValue {
		t.Fatalf("v flag arity: %+v", tok)
	}
	if tok := m.Flags[4]; tok.Flag != 'q' || tok.HasValue() {
		t.Fatalf("q flag: %+v", tok)
	}
}

func TestMetaSetWithValue(t *testing.T) {
	wire := []byte("ms key 11 C5 O2\r\nhello world\r\n")
	d := NewDecoder(Config{})
	frames := drain(t, d, wire, 4)
	m := frames[0].Meta
	if string(m.Command) != "ms" || string(m.Value) != "hello world" {
		t.Fatalf("ms decode: %+v", m)
	}
	n, err := m.Datlen()
	if err != nil || n != 11 {
		t.Fatalf("datlen: %d %v", n, err)
	}
}

func TestMetaResponseVariants(t *testing.T) {
	cases := []string{
		"HD c9 O3 k\r\n",
		"NS\r\n",
		"VA 5 v5\r\nabcde\r\n",
		"EN unknown command verb\r\n",
	}
	wire := []byte(cases[0] + cases[1] + cases[2] + cases[3])
	d := NewDecoder(Config{})
	frames := drain(t, d, wire, 3)
	if len(frames) != 4 {
		t.Fatalf("frames=%d", len(frames))
	}
	if string(frames[3].Meta.Message) != "unknown command verb" {
		t.Fatalf("EN message: %q", frames[3].Meta.Message)
	}
	if string(frames[2].Meta.Value) != "abcde" {
		t.Fatalf("VA value: %q", frames[2].Meta.Value)
	}
}

func TestMetaMalformedInputs(t *testing.T) {
	cases := []struct {
		name string
		wire string
		want error
	}{
		{"double space", "mg  key\r\n", ErrIllegalWhitespace},
		{"trailing space", "mg key \r\n", ErrIllegalWhitespace},
		{"bare cr", "mg key\rnot\n", ErrIllegalWhitespace},
		{"duplicate flag", "mg key q q\r\n", ErrDuplicateFlag},
		{"unknown flag", "mg key Z\r\n", ErrUnknownFlag},
		{"bool with value", "mg key q1\r\n", ErrMalformedFlag},
		{"value without arg", "mg key t\r\n", ErrMalformedFlag},
		{"unknown command", "zz key\r\n", ErrUnknownCommand},
		{"missing key", "mg\r\n", ErrInvalidMetaArgument},
		{"bad terminator", "ms key 3\r\nabcXX", ErrValueTerminator},
		{"tab whitespace", "mg\tkey\r\n", ErrIllegalByte},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			d := NewDecoder(Config{})
			_, _ = d.Feed([]byte(tc.wire))
			var err error
			for {
				_, err = d.Next()
				if errors.Is(err, ErrNeedMoreData) {
					t.Fatalf("%s: unexpectedly incomplete", tc.name)
				}
				if err != nil {
					break
				}
			}
			if !errors.Is(err, tc.want) {
				t.Fatalf("%s: got %v want %v", tc.name, err, tc.want)
			}
		})
	}
}

func TestMetaValueDeclaredOversize(t *testing.T) {
	wire := []byte("ms key 104857600\r\nx\r\n")
	d := NewDecoder(Config{MaxFrameSize: 4096})
	_, _ = d.Feed(wire)
	_, err := d.Next()
	if !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("got %v", err)
	}
}

func TestMetaEmptyLineRejected(t *testing.T) {
	for _, wire := range []string{"\r\n", "mg key\r\n\r\n"} {
		d := NewDecoder(Config{})
		_, _ = d.Feed([]byte(wire))
		var sawError bool
		for {
			_, err := d.Next()
			if errors.Is(err, ErrNeedMoreData) {
				break
			}
			if err != nil {
				sawError = true
				break
			}
		}
		if !sawError {
			t.Fatalf("wire %q: expected error", wire)
		}
	}
}

func TestPermissiveFlags(t *testing.T) {
	wire := []byte("mg key q Z9\r\n")
	d := NewDecoder(Config{PermissiveFlags: true})
	frames := drain(t, d, wire, 2)
	tok, ok := frames[0].Meta.Flag('Z')
	if !ok || string(tok.Value) != "9" {
		t.Fatalf("permissive token: %+v %v", tok, ok)
	}
	// Duplicates remain fatal even in permissive mode.
	d2 := NewDecoder(Config{PermissiveFlags: true})
	_, _ = d2.Feed([]byte("mg key q q\r\n"))
	if _, err := d2.Next(); !errors.Is(err, ErrDuplicateFlag) {
		t.Fatalf("got %v", err)
	}
}

func TestOpcodeTableComplete(t *testing.T) {
	known := []uint8{
		OpGet, OpSet, OpAdd, OpReplace, OpDelete, OpIncrement, OpDecrement,
		OpQuit, OpFlush, OpGetQ, OpNoop, OpVersion, OpGetK, OpGetKQ,
		OpAppend, OpPrepend, OpStat, OpSetQ, OpAddQ, OpReplaceQ, OpDeleteQ,
		OpIncrementQ, OpDecrementQ, OpQuitQ, OpFlushQ, OpAppendQ, OpPrependQ,
		OpTouch, OpGat, OpGatQ, OpGatK, OpGatKQ, OpSaslListMechs, OpSaslAuth,
		OpSaslStep, OpRGet, OpRSet, OpRSetQ, OpRAppend, OpRAppendQ, OpRPrepend,
		OpRPrependQ, OpRDelete, OpRDeleteQ, OpRIncr, OpRIncrQ, OpRDecr,
		OpRDecrQ, OpSetVBucket, OpGetVBucket, OpDelVBucket, OpTAPConnect,
		OpTAPMutation, OpTAPDelete, OpTAPFlush, OpTAPOpaque, OpTAPVBucketSet,
		OpTAPCheckpointStart, OpTAPCheckpointEnd, OpGetMeta, OpGetMetaQ,
		OpSetMeta, OpSetMetaQ, OpDelMeta, OpDelMetaQ, OpArithMeta, OpArithMetaQ,
	}
	quietCount := 0
	for _, op := range known {
		info, ok := LookupOpcode(op)
		if !ok {
			t.Fatalf("opcode 0x%02x missing", op)
		}
		if info.Quiet {
			quietCount++
			if !IsQuietOpcode(op) {
				t.Fatalf("quiet mismatch 0x%02x", op)
			}
		}
	}
	if quietCount != 24 {
		t.Fatalf("quiet opcodes=%d want 24", quietCount)
	}
	if _, ok := LookupOpcode(0x77); ok {
		t.Fatal("unknown opcode should not be reported")
	}
}

func TestHalfFrameThenCompletion(t *testing.T) {
	wire := buildBinaryFrame(t, 0x81, OpNoop, 0, 5, 0, nil, nil, nil)
	for _, cut := range []int{1, 7, 23, 24} {
		d := NewDecoder(Config{})
		_, _ = d.Feed(wire[:cut])
		f1, err := d.Next()
		if cut < len(wire) && !errors.Is(err, ErrNeedMoreData) {
			t.Fatalf("cut=%d: %v", cut, err)
		}
		if cut == len(wire) {
			if err != nil || !bytes.Equal(f1.Binary.Raw, wire) {
				t.Fatalf("cut=%d full frame: %v", cut, err)
			}
			continue
		}
		_, _ = d.Feed(wire[cut:])
		f, err := d.Next()
		if err != nil {
			t.Fatalf("cut=%d completion: %v", cut, err)
		}
		if !bytes.Equal(f.Binary.Raw, wire) {
			t.Fatalf("cut=%d raw mismatch", cut)
		}
	}
}
