package ethercat

import (
	"bytes"
	"errors"
	"testing"
)

func sampleDatagrams() []Datagram {
	return []Datagram{
		{Command: CmdAPRD, Index: 0, Address: 0x0001_0100, Data: []byte{1, 2, 3, 4}, WKC: 1},
		{Command: CmdLRW, Index: 1, Address: 0x1000, Data: make([]byte, 8), WKC: 2},
		{Command: CmdFPRD, Index: 2, Address: 0x0003_0910, Data: []byte{0xAA, 0xBB}, WKC: 1},
		{Command: CmdNOP, Index: 3, Data: nil, WKC: 0},
	}
}

func TestEncodeDecodeRoundTrip(t *testing.T) {
	in := sampleDatagrams()
	wire, err := EncodeFrame(nil, in)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	wantLen, _ := EncodedFrameLen(in)
	if len(wire) != wantLen {
		t.Fatalf("wire len = %d, want %d", len(wire), wantLen)
	}

	out, err := DecodeFrameInto(wire, make([]Datagram, 0, 8), Policy{})
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if len(out) != len(in) {
		t.Fatalf("datagram count = %d, want %d", len(out), len(in))
	}
	for i := range in {
		got, want := out[i], in[i]
		if got.Command != want.Command || got.Index != want.Index ||
			got.Address != want.Address || got.DataLen != uint16(len(want.Data)) ||
			got.WKC != want.WKC || !bytes.Equal(got.Data, want.Data) {
			t.Fatalf("datagram %d mismatch: %+v vs %+v", i, got, want)
		}
		if i < len(in)-1 {
			if !got.More {
				t.Fatalf("datagram %d: M flag should be set", i)
			}
		} else if got.More {
			t.Fatalf("final datagram must clear M flag")
		}
	}

	re, err := EncodeFrame(nil, out)
	if err != nil || !bytes.Equal(re, wire) {
		t.Fatalf("re-encode mismatch: %v", err)
	}
}

func TestCommandMnemonicsAndClasses(t *testing.T) {
	cases := map[Command]string{
		CmdNOP: "NOP", CmdAPRD: "APRD", CmdFRMW: "FRMW", CmdLRW: "LRW", CmdBRD: "BRD",
	}
	for c, name := range cases {
		if c.String() != name || !c.Valid() {
			t.Fatalf("command %s naming/validity", name)
		}
	}
	if Command(0x0F).Valid() || Command(0x10).Valid() {
		t.Fatal("reserved codes must be invalid")
	}
	if !CmdLRD.IsLogical() || CmdFPRD.IsLogical() || !CmdAPWR.IsAutoIncrement() ||
		!CmdBWR.IsBroadcast() || !CmdFPRW.IsConfigured() {
		t.Fatal("command classification wrong")
	}
	if CmdNOP.WKCIncrement() != 0 || CmdLRD.WKCIncrement() != 1 || CmdLRW.WKCIncrement() != 2 {
		t.Fatal("WKC increment table wrong")
	}
	if w, ok := ExpectedWKC(CmdLRW, 3); !ok || w != 6 {
		t.Fatalf("expected WKC = %d,%v", w, ok)
	}
	if _, ok := ExpectedWKC(CmdLRW, 40000); ok {
		t.Fatal("WKC overflow must be rejected")
	}
}

func TestWKCBoundaryCheck(t *testing.T) {
	d := Datagram{Command: CmdFPRW, WKC: 4}
	if err := d.CheckWKC(2); err != nil {
		t.Fatalf("WKC 4 for 2 RW participants should pass: %v", err)
	}
	if err := d.CheckWKC(3); !errors.Is(err, ErrWKC) {
		t.Fatalf("want ErrWKC, got %v", err)
	}
}

func TestOuterLengthClosure(t *testing.T) {
	wire, _ := EncodeFrame(nil, sampleDatagrams())

	// Shrink the declared 11-bit length by one: the chain can no longer close.
	bad := append([]byte(nil), wire...)
	hdr := uint16(bad[0]) | uint16(bad[1])<<8
	declared := (hdr >> 4) & 0x07FF
	if declared < 2 {
		t.Fatal("test frame too small to mutate length")
	}
	newHdr := ((declared - 1) << 4) | frameType
	bad[0] = byte(newHdr)
	bad[1] = byte(newHdr >> 8)
	_, err := DecodeFrame(bad)
	if !errors.Is(err, ErrTruncated) && !errors.Is(err, ErrFrameLength) {
		t.Fatalf("length conflict not detected: %v", err)
	}

	// Grow declared length beyond the physical buffer.
	grow := append([]byte(nil), wire...)
	grownHdr := (uint16(len(wire)+32) << 4) | frameType
	grow[0] = byte(grownHdr)
	grow[1] = byte(grownHdr >> 8)
	_, err = DecodeFrame(grow)
	if !errors.Is(err, ErrTruncated) {
		t.Fatalf("truncation not detected: %v", err)
	}
}

func TestMoreFlagAtPayloadEnd(t *testing.T) {
	wire, _ := EncodeFrame(nil, sampleDatagrams())
	// Force M on the final datagram (its header starts after 3 datagrams).
	var pos int = FrameHeaderLen
	for i := 0; i < 3; i++ {
		l := uint16(wire[pos+6]) | uint16(wire[pos+7])<<8
		pos += DatagramHeaderLen + int(l&0x07FF) + WKCLen
	}
	wire[pos+7] |= 0x80
	_, err := DecodeFrame(wire)
	if !errors.Is(err, ErrMoreAtEnd) {
		t.Fatalf("want ErrMoreAtEnd, got %v", err)
	}

	// Clear M on the first datagram while payload remains: chain closes early.
	wire2, _ := EncodeFrame(nil, sampleDatagrams())
	wire2[FrameHeaderLen+7] &^= 0x80
	_, err = DecodeFrame(wire2)
	if !errors.Is(err, ErrChainNotClosed) {
		t.Fatalf("want ErrChainNotClosed, got %v", err)
	}
}

func TestReservedBitsAndBadType(t *testing.T) {
	wire, _ := EncodeFrame(nil, sampleDatagrams())

	flagged := append([]byte(nil), wire...)
	flagged[1] |= 0x80 // frame header reserved bit 15
	if _, err := DecodeFrame(flagged); !errors.Is(err, ErrReservedBit) {
		t.Fatalf("frame reserved bit: %v", err)
	}
	loose, err := DecodeFrameWithPolicy(flagged, Policy{AllowReservedBits: true})
	if err != nil || len(loose) != 4 {
		t.Fatalf("loose policy should accept: %v %d", err, len(loose))
	}

	typed := append([]byte(nil), wire...)
	typed[0] &^= 0x0F
	typed[0] |= 0x02 // type != 1
	if _, err := DecodeFrame(typed); !errors.Is(err, ErrBadType) {
		t.Fatalf("bad type: %v", err)
	}

	// Reserved bits 14-12 of datagram length word.
	dg := append([]byte(nil), wire...)
	dg[FrameHeaderLen+7] |= 0x70
	if _, err := DecodeFrame(dg); !errors.Is(err, ErrReservedBit) {
		t.Fatalf("datagram reserved bits: %v", err)
	}
}

func TestAddressBoundsAndDCAlignment(t *testing.T) {
	// Physical offset + length wraps the 16-bit register space.
	d := []Datagram{{
		Command: CmdFPWR, Address: 0x0000_FFF0,
		Data: make([]byte, 32),
	}}
	wire, err := EncodeFrame(nil, d)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := DecodeFrame(wire); !errors.Is(err, ErrAddressOverflow) {
		t.Fatalf("physical overflow: %v", err)
	}

	// Logical address + length wraps the 32-bit space.
	l := []Datagram{{
		Command: CmdLRD, Address: 0xFFFF_FFF0,
		Data: make([]byte, 32),
	}}
	lwire, _ := EncodeFrame(nil, l)
	if _, err := DecodeFrame(lwire); !errors.Is(err, ErrAddressOverflow) {
		t.Fatalf("logical overflow: %v", err)
	}

	// DC window access must be word aligned.
	dc := []Datagram{{
		Command: CmdFPRD, Address: 0x0000_0901,
		Data: make([]byte, 2),
	}}
	dcwire, _ := EncodeFrame(nil, dc)
	if _, err := DecodeFrame(dcwire); !errors.Is(err, ErrAlignment) {
		t.Fatalf("DC alignment: %v", err)
	}
	ok, err := DecodeFrameWithPolicy(dcwire, Policy{AllowUnalignedDC: true})
	if err != nil || len(ok) != 1 {
		t.Fatalf("unaligned policy override failed: %v", err)
	}

	// Aligned DC access at 0x0910 with even length passes.
	good := []Datagram{{Command: CmdBRD, Address: 0x0910, Data: []byte{0, 0, 0, 0}}}
	gwire, _ := EncodeFrame(nil, good)
	if _, err := DecodeFrame(gwire); err != nil {
		t.Fatalf("aligned DC should pass: %v", err)
	}
}

func TestMalformedInputsNeverPanic(t *testing.T) {
	inputs := [][]byte{
		nil, {}, {0x01}, {0xFF, 0xFF},
		make([]byte, 2), make([]byte, 64),
		append([]byte{0x11, 0x00}, make([]byte, 20)...),
		append([]byte{0x01, 0x00}, make([]byte, 300)...), // truncated large frame
	}
	for i, in := range inputs {
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("input %d panicked: %v", i, r)
				}
			}()
			ds, err := DecodeFrame(in)
			if err == nil && len(ds) == 0 {
				t.Fatalf("input %d: empty success", i)
			}
		}()
	}
}

func TestUnknownCommandPolicy(t *testing.T) {
	wire, _ := EncodeFrame(nil, []Datagram{{Command: CmdNOP, Data: []byte{1}}})
	wire[FrameHeaderLen] = 0x0F
	if _, err := DecodeFrame(wire); !errors.Is(err, ErrUnknownCommand) {
		t.Fatalf("reserved command: %v", err)
	}
	if _, err := DecodeFrameWithPolicy(wire, Policy{AllowUnknownCommands: true}); err != nil {
		t.Fatalf("loose command policy: %v", err)
	}
	wire[FrameHeaderLen] = 0x10
	if _, err := DecodeFrameWithPolicy(wire, Policy{AllowUnknownCommands: true}); !errors.Is(err, ErrUnknownCommand) {
		t.Fatal("code > 0x0F must never decode")
	}
}

func TestStripPadding(t *testing.T) {
	wire, _ := EncodeFrame(nil, sampleDatagrams())
	padded := append(append([]byte(nil), wire...), make([]byte, 18)...)
	stripped, err := StripPadding(padded)
	if err != nil || !bytes.Equal(stripped, wire) {
		t.Fatalf("padding strip: %v len=%d", err, len(stripped))
	}
	if _, err := StripPadding(wire[:3]); !errors.Is(err, ErrTruncated) {
		t.Fatal("short input must error")
	}
}

func TestWKCPolicyCallback(t *testing.T) {
	wire, _ := EncodeFrame(nil, sampleDatagrams())
	var seen int
	p := Policy{CheckWKC: func(d *Datagram) error {
		seen++
		if d.Command == CmdNOP && d.WKC != 0 {
			return ErrWKC
		}
		return nil
	}}
	ds, err := DecodeFrameWithPolicy(wire, p)
	if err != nil || seen != len(ds) {
		t.Fatalf("callback invoked %d times: %v", seen, err)
	}
}
