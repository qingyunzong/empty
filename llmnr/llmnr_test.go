package llmnr

import (
	"bytes"
	"errors"
	"testing"
)

// builder is a small hand-rolled LLMNR packet builder for malformed inputs.
type builder struct {
	buf []byte
}

func newBuilder(id uint16, flags uint16, qd, an, ns, ar uint16) *builder {
	b := &builder{}
	b.u16(id)
	b.u16(flags)
	b.u16(qd)
	b.u16(an)
	b.u16(ns)
	b.u16(ar)
	return b
}

func (b *builder) u16(v uint16) *builder {
	b.buf = append(b.buf, byte(v>>8), byte(v))
	return b
}

func (b *builder) u32(v uint32) *builder {
	b.buf = appendBeUint32(b.buf, v)
	return b
}

func (b *builder) raw(p []byte) *builder {
	b.buf = append(b.buf, p...)
	return b
}

func (b *builder) label(s string) *builder {
	b.buf = append(b.buf, byte(len(s)))
	b.buf = append(b.buf, s...)
	return b
}

func (b *builder) endName() *builder {
	b.buf = append(b.buf, 0)
	return b
}

func (b *builder) question(name string, qtype, class uint16) *builder {
	return b.label(name).endName().u16(qtype).u16(class)
}

func (b *builder) record(name string, rtype, class uint16, ttl uint32, rdata []byte) *builder {
	b.label(name).endName().u16(rtype).u16(class).u32(ttl).u16(uint16(len(rdata))).raw(rdata)
	return b
}

func validQuery() []byte {
	return newBuilder(0x1234, 0x0000, 1, 0, 0, 0).
		question("host", TypeA, ClassIN).buf
}

func validResponse() []byte {
	return newBuilder(0x1234, FlagQR, 1, 1, 0, 0).
		question("host", TypeA, ClassIN).
		record("host", TypeA, ClassIN, 30, []byte{192, 0, 2, 1}).buf
}

func TestDecodeValidQueryAndResponse(t *testing.T) {
	msg, err := Decode(validQuery())
	if err != nil {
		t.Fatalf("query decode: %v", err)
	}
	if msg.Header.ID != 0x1234 || msg.Header.Flags.IsResponse() {
		t.Fatalf("unexpected header: %+v", msg.Header)
	}
	if got := msg.Questions[0].Name.String(); got != "host" {
		t.Fatalf("name = %q", got)
	}
	if msg.Questions[0].Type != TypeA || msg.Questions[0].Class != ClassIN {
		t.Fatalf("bad question: %+v", msg.Questions[0])
	}

	resp, err := Decode(validResponse())
	if err != nil {
		t.Fatalf("response decode: %v", err)
	}
	if len(resp.Answers) != 1 || !bytes.Equal(resp.Answers[0].RData, []byte{192, 0, 2, 1}) {
		t.Fatalf("bad answer: %+v", resp.Answers)
	}
	if resp.Answers[0].TTL != 30 {
		t.Fatalf("ttl = %d", resp.Answers[0].TTL)
	}
}

func TestShortPackets(t *testing.T) {
	for n := 0; n < HeaderLen; n++ {
		if _, err := Decode(make([]byte, n)); !errors.Is(err, ErrShortPacket) {
			t.Fatalf("len %d: got %v want ErrShortPacket", n, err)
		}
	}
}

func TestFlagConstraints(t *testing.T) {
	cases := []struct {
		name  string
		flags uint16
		want  error
	}{
		{"tentative query", FlagT, ErrIllegalTentative},
		{"tentative response", FlagQR | FlagT, ErrIllegalTentative},
		{"opcode set", 0x0800, ErrReservedSet},
		{"z bit set", reservedZ, ErrReservedSet},
		{"query rcode", 0x0001, ErrQueryRCode},
		{"query conflict", FlagC, ErrQueryFlag},
		{"query truncated", FlagTC, ErrQueryFlag},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			pkt := newBuilder(1, tc.flags, 0, 0, 0, 0).buf
			if _, err := Decode(pkt); !errors.Is(err, tc.want) {
				t.Fatalf("got %v want %v", err, tc.want)
			}
		})
	}

	// TC and C are legal on responses; non-zero RCODE is a response option.
	legal := newBuilder(1, FlagQR|FlagTC|FlagC|0x0001, 0, 0, 0, 0).buf
	if _, err := Decode(legal); err != nil {
		t.Fatalf("legal response flags rejected: %v", err)
	}
}

func TestContradictoryCounts(t *testing.T) {
	cases := []struct {
		name           string
		flags          uint16
		qd, an, ns, ar uint16
		relax          func(*Config)
		want           error
	}{
		{"two questions query", 0, 2, 0, 0, 0, nil, ErrContradictoryCount},
		{"authority present", FlagQR, 0, 0, 1, 0, nil, ErrContradictoryCount},
		{"answer in query", 0, 0, 1, 0, 0, nil, ErrContradictoryCount},
		{"two questions relaxed", 0, 2, 0, 0, 0,
			func(c *Config) { c.AllowMultipleQuestions = true }, nil},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			pkt := newBuilder(1, tc.flags, tc.qd, tc.an, tc.ns, tc.ar).buf
			config := Config{}
			if tc.relax != nil {
				tc.relax(&config)
			}
			decoder := NewDecoderWithConfig(config)
			_, err := decoder.Decode(pkt)
			if tc.want == nil {
				// Relaxed count still yields an empty parse in these cases.
				if err != nil && !errors.Is(err, ErrTruncated) {
					t.Fatalf("unexpected err %v", err)
				}
				return
			}
			if !errors.Is(err, tc.want) {
				t.Fatalf("got %v want %v", err, tc.want)
			}
		})
	}
}
