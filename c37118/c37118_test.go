package c37118_test

import (
	"bytes"
	"errors"
	"reflect"
	"testing"

	"prescreen.local/ps-e76d440f2c/c37118"
)

func roundTrip(t *testing.T, d *c37118.Decoder, f c37118.Frame) {
	t.Helper()
	wire := mustMarshal(t, f)
	got := decodeExactly(t, d, wire)
	if !reflect.DeepEqual(f, got) {
		t.Fatalf("round trip mismatch:\n got: %#v\nwant: %#v", got, f)
	}
	wire2 := mustMarshal(t, got)
	if !bytes.Equal(wire, wire2) {
		t.Fatalf("re-encoded bytes differ:\n got %x\nwant %x", wire2, wire)
	}
}

func TestRoundTripConfig2(t *testing.T) {
	roundTrip(t, c37118.NewDecoder(), testConfig())
}

func TestRoundTripConfig1(t *testing.T) {
	cfg := testConfig()
	cfg1 := &c37118.ConfigFrame{
		Header:   cfg.Header,
		Kind:     c37118.FrameConfig1,
		Stations: cfg.Stations[:1],
		TimeBase: cfg.TimeBase,
		DataRate: cfg.DataRate,
	}
	roundTrip(t, c37118.NewDecoder(), cfg1)
}

func TestRoundTripData(t *testing.T) {
	roundTrip(t, c37118.NewDecoder(c37118.WithConfig(testConfig())), testDataFrame())
}

func TestRoundTripDataWithoutConfig(t *testing.T) {
	df := testDataFrame()
	wire := mustMarshal(t, df)
	got := decodeExactly(t, c37118.NewDecoder(), wire)
	raw, ok := got.(*c37118.DataFrame)
	if !ok {
		t.Fatalf("got %T, want *DataFrame", got)
	}
	if raw.Raw == nil || raw.Stations != nil {
		t.Fatalf("expected raw payload only, got %+v", raw)
	}
	if wire2 := mustMarshal(t, got); !bytes.Equal(wire, wire2) {
		t.Fatalf("raw re-encode differs")
	}
}

func TestRoundTripHeader(t *testing.T) {
	roundTrip(t, c37118.NewDecoder(), testHeaderFrame())
}

func TestRoundTripCommand(t *testing.T) {
	roundTrip(t, c37118.NewDecoder(), testCommandFrame())
}

func TestRoundTripExtendedCommand(t *testing.T) {
	roundTrip(t, c37118.NewDecoder(), testExtCommandFrame())
}

func TestDecoderAutoConfig(t *testing.T) {
	cfgWire := mustMarshal(t, testConfig())
	dataWire := mustMarshal(t, testDataFrame())
	d := c37118.NewDecoder()
	stream := append(append([]byte{}, cfgWire...), dataWire...)
	if _, err := d.Write(stream); err != nil {
		t.Fatal(err)
	}
	f1, err := d.Next()
	if err != nil {
		t.Fatal(err)
	}
	if _, ok := f1.(*c37118.ConfigFrame); !ok {
		t.Fatalf("first frame = %T, want *ConfigFrame", f1)
	}
	f2, err := d.Next()
	if err != nil {
		t.Fatal(err)
	}
	df, ok := f2.(*c37118.DataFrame)
	if !ok || df.Stations == nil {
		t.Fatalf("data frame not parsed against auto config: %#v", f2)
	}
	if len(df.Stations) != 2 || len(df.Stations[1].Phasors) != 3 {
		t.Fatalf("unexpected station layout: %+v", df.Stations)
	}
}

// collectRejects feeds the stream and returns all rejections.
func collectRejects(t *testing.T, d *c37118.Decoder, stream []byte) []*c37118.RejectError {
	t.Helper()
	if _, err := d.Write(stream); err != nil {
		t.Fatalf("write: %v", err)
	}
	var out []*c37118.RejectError
	for {
		_, err := d.Next()
		if errors.Is(err, c37118.ErrNeedMoreData) {
			break
		}
		if err == nil {
			continue // valid frames are not rejections
		}
		var rej *c37118.RejectError
		if !errors.As(err, &rej) {
			t.Fatalf("unexpected error: %v", err)
		}
		out = append(out, rej)
	}
	if err := d.Close(); err != nil {
		var rej *c37118.RejectError
		if !errors.As(err, &rej) {
			t.Fatalf("close: %v", err)
		}
		out = append(out, rej)
	}
	return out
}

func TestRejectMalformed(t *testing.T) {
	cfgWire := mustMarshal(t, testConfig())
	dataWire := mustMarshal(t, testDataFrame())

	// Inflated PHNMR in the first station block: offset 14 (header) +
	// 16 (STN) + 2 (IDCODE) + 2 (FORMAT).
	inflated := append([]byte(nil), cfgWire...)
	inflated[34] = 0x07
	inflated[35] = 0xFF
	inflated = fixCRC(inflated)

	// NUM_PMU lying about the station count (2 bytes before DATA_RATE+CHK).
	badNumPMU := append([]byte(nil), cfgWire...)
	n := len(badNumPMU)
	badNumPMU[n-6] = 0
	badNumPMU[n-5] = 5
	badNumPMU = fixCRC(badNumPMU)

	// Data frame carrying two more payload bytes than the config declares.
	conflict := make([]byte, 0, len(dataWire)+2)
	conflict = append(conflict, dataWire[:len(dataWire)-2]...)
	conflict = append(conflict, 0, 0)
	conflict = append(conflict, 0, 0) // placeholder CHK
	conflict[2] = byte((len(dataWire) + 2) >> 8)
	conflict[3] = byte(len(dataWire) + 2)
	conflict = fixCRC(conflict)

	badCRC := append([]byte(nil), dataWire...)
	badCRC[len(badCRC)-3] ^= 0xFF

	cases := []struct {
		name    string
		stream  []byte
		cfg     *c37118.ConfigFrame
		maxSize int
		want    c37118.Reason
	}{
		{"garbage then frame", append([]byte{0x00, 0x11, 0x22}, dataWire...), nil, 0, c37118.ReasonGarbage},
		{"reserved sync bit set", []byte{0xAA, 0x82, 0x00, 0x12}, nil, 0, c37118.ReasonBadSync},
		{"version zero", []byte{0xAA, 0x00, 0x00, 0x12}, nil, 0, c37118.ReasonBadSync},
		{"version fifteen", []byte{0xAA, 0x0F, 0x00, 0x12}, nil, 0, c37118.ReasonBadSync},
		{"unknown frame type", []byte{0xAA, 0x62, 0x00, 0x12}, nil, 0, c37118.ReasonBadSync},
		{"size below header", []byte{0xAA, 0x02, 0x00, 0x08, 0x99}, nil, 0, c37118.ReasonBadSize},
		{"size above limit", dataWire, nil, 32, c37118.ReasonBadSize},
		{"crc failure", badCRC, nil, 0, c37118.ReasonBadCRC},
		{"inflated channel counts", inflated, nil, 0, c37118.ReasonBadPayload},
		{"num_pmu mismatch", badNumPMU, nil, 0, c37118.ReasonBadPayload},
		{"payload conflicts config", conflict, testConfig(), 0, c37118.ReasonBadPayload},
		{"truncated tail", dataWire[:len(dataWire)-3], nil, 0, c37118.ReasonTruncated},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			var opts []c37118.DecoderOption
			if tc.cfg != nil {
				opts = append(opts, c37118.WithConfig(tc.cfg))
			}
			if tc.maxSize != 0 {
				opts = append(opts, c37118.WithMaxFrameSize(tc.maxSize))
			}
			d := c37118.NewDecoder(opts...)
			rejects := collectRejects(t, d, tc.stream)
			if len(rejects) == 0 {
				t.Fatalf("no rejection reported")
			}
			found := false
			for _, r := range rejects {
				if r.Reason == tc.want {
					found = true
				}
			}
			if !found {
				t.Fatalf("no rejection with reason %q in %v", tc.want, rejects)
			}
		})
	}
}

// TestNoPanicAdversarial hammers the decoder with mutated frames; the test
// fails on any panic.
func TestNoPanicAdversarial(t *testing.T) {
	cfgWire := mustMarshal(t, testConfig())
	dataWire := mustMarshal(t, testDataFrame())
	base := append(append([]byte{}, cfgWire...), dataWire...)
	for i := 0; i < len(base); i++ {
		for _, delta := range []byte{0x01, 0x80, 0xFF} {
			mut := append([]byte(nil), base...)
			mut[i] ^= delta
			d := c37118.NewDecoder(c37118.WithConfig(testConfig()))
			_, _ = d.Write(mut)
			for {
				_, err := d.Next()
				if errors.Is(err, c37118.ErrNeedMoreData) {
					break
				}
				if err == nil {
					continue
				}
			}
			_ = d.Close()
		}
	}
	for cut := 0; cut <= len(base); cut++ {
		d := c37118.NewDecoder(c37118.WithConfig(testConfig()))
		_, _ = d.Write(base[:cut])
		for {
			_, err := d.Next()
			if errors.Is(err, c37118.ErrNeedMoreData) {
				break
			}
		}
		_ = d.Close()
	}
}
