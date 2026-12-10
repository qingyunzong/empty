package c37118_test

import (
	"encoding/hex"
	"errors"
	"fmt"
	"testing"

	"prescreen.local/ps-e76d440f2c/c37118"
)

// crc16CCITT duplicates the wire checksum so tests can repair CRCs after
// mutating frames.
func crc16CCITT(data []byte) uint16 {
	crc := uint16(0xFFFF)
	for _, b := range data {
		crc ^= uint16(b) << 8
		for i := 0; i < 8; i++ {
			if crc&0x8000 != 0 {
				crc = crc<<1 ^ 0x1021
			} else {
				crc <<= 1
			}
		}
	}
	return crc
}

// fixCRC returns a copy of wire with a recomputed checksum.
func fixCRC(wire []byte) []byte {
	out := append([]byte(nil), wire...)
	c := crc16CCITT(out[:len(out)-2])
	out[len(out)-2] = byte(c >> 8)
	out[len(out)-1] = byte(c)
	return out
}

func digNames(n int) []string {
	s := make([]string, n)
	for i := range s {
		s[i] = fmt.Sprintf("D%02d", i)
	}
	return s
}

func testConfig() *c37118.ConfigFrame {
	return &c37118.ConfigFrame{
		Header: c37118.Header{
			IDCode:      7,
			SOC:         1700000000,
			FracSec:     123456,
			TimeQuality: 0x0A,
			Version:     2,
		},
		Kind: c37118.FrameConfig2,
		Stations: []c37118.StationConfig{
			{
				Name:         "PMU-ALPHA",
				IDCode:       7,
				Format:       0,
				PhasorNames:  []string{"VA", "IA"},
				AnalogNames:  []string{"P"},
				DigitalNames: digNames(16),
				PhUnits:      []uint16{0, 1},
				AnUnits:      []uint16{0},
				DigUnits:     []uint32{0x0000FFFF},
				Fnom:         1,
				CfgCnt:       3,
			},
			{
				Name:         "PMU-BETA",
				IDCode:       8,
				Format:       c37118.FmtPhasorPolar | c37118.FmtPhasorFloat | c37118.FmtAnalogFloat | c37118.FmtFreqFloat,
				PhasorNames:  []string{"VA1", "VB1", "VC1"},
				AnalogNames:  []string{"P", "Q"},
				DigitalNames: digNames(32),
				PhUnits:      []uint16{0, 0, 1},
				AnUnits:      []uint16{0, 0},
				DigUnits:     []uint32{0xAAAA, 0x5555},
				Fnom:         0,
				CfgCnt:       1,
			},
		},
		TimeBase: 1000000,
		DataRate: 50,
	}
}

// testDataFrame matches testConfig channel-for-channel.
func testDataFrame() *c37118.DataFrame {
	return &c37118.DataFrame{
		Header: c37118.Header{
			IDCode:      7,
			SOC:         1700000001,
			FracSec:     500000,
			TimeQuality: 0x0A,
			Version:     2,
		},
		Stations: []c37118.DataStation{
			{
				Stat:    0,
				Format:  0,
				Phasors: []c37118.Phasor{{Real: 12000, Imag: -3000}, {Real: 500, Imag: 800}},
				Freq:    25,
				DFreq:   -10,
				Analog:  []float64{4200},
				Digital: []uint16{0x00FF},
			},
			{
				Stat:   1,
				Format: c37118.FmtPhasorPolar | c37118.FmtPhasorFloat | c37118.FmtAnalogFloat | c37118.FmtFreqFloat,
				Phasors: []c37118.Phasor{
					{Real: 7300.5, Imag: 0.125},
					{Real: 7250.25, Imag: 2.09375},
					{Real: 7280.5, Imag: -2.09375},
				},
				Freq:    50.015625,
				DFreq:   0.0625,
				Analog:  []float64{1.5, -2.75},
				Digital: []uint16{0xAAAA, 0x5555},
			},
		},
	}
}

func testHeaderFrame() *c37118.HeaderFrame {
	return &c37118.HeaderFrame{
		Header: c37118.Header{IDCode: 7, SOC: 1700000002, Version: 2},
		Data:   []byte("WAMS lab PMU cluster north; firmware 3.1.4"),
	}
}

func testCommandFrame() *c37118.CommandFrame {
	return &c37118.CommandFrame{
		Header:  c37118.Header{IDCode: 7, SOC: 1700000003, Version: 2},
		Command: c37118.CmdDataOn,
	}
}

func testExtCommandFrame() *c37118.CommandFrame {
	return &c37118.CommandFrame{
		Header:  c37118.Header{IDCode: 7, SOC: 1700000004, Version: 2},
		Command: c37118.CmdExtended,
		Ext:     []byte{0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02},
	}
}

func mustMarshal(t testing.TB, f c37118.Frame) []byte {
	t.Helper()
	b, err := f.MarshalBinary()
	if err != nil {
		t.Fatalf("marshal %T: %v", f, err)
	}
	return b
}

// decodeExactly feeds wire and expects exactly one frame and no rejection.
func decodeExactly(t *testing.T, d *c37118.Decoder, wire []byte) c37118.Frame {
	t.Helper()
	if _, err := d.Write(wire); err != nil {
		t.Fatalf("write: %v", err)
	}
	f, err := d.Next()
	if err != nil {
		t.Fatalf("next: %v", err)
	}
	if _, err := d.Next(); err != c37118.ErrNeedMoreData {
		t.Fatalf("expected ErrNeedMoreData after frame, got %v", err)
	}
	return f
}

type rejectSig struct {
	off, ln uint64
	reason  c37118.Reason
}

type streamSig struct {
	frames  []string
	rejects []rejectSig
}

// decodeChunks runs a decoder over the chunks and records the frame and
// rejection sequence. Frames are identified by their re-encoded wire form.
func decodeChunks(chunks [][]byte) (streamSig, error) {
	d := c37118.NewDecoder()
	var sig streamSig
	drain := func() error {
		for {
			f, err := d.Next()
			if errors.Is(err, c37118.ErrNeedMoreData) {
				return nil
			}
			var rej *c37118.RejectError
			if errors.As(err, &rej) {
				sig.rejects = append(sig.rejects, rejectSig{rej.Offset, rej.Length, rej.Reason})
				continue
			}
			if err != nil {
				return err
			}
			b, err := f.MarshalBinary()
			if err != nil {
				return fmt.Errorf("re-marshal %T: %w", f, err)
			}
			sig.frames = append(sig.frames, hex.EncodeToString(b))
		}
	}
	for _, c := range chunks {
		if _, err := d.Write(c); err != nil {
			return sig, err
		}
		if err := drain(); err != nil {
			return sig, err
		}
	}
	if err := d.Close(); err != nil {
		var rej *c37118.RejectError
		if !errors.As(err, &rej) {
			return sig, err
		}
		sig.rejects = append(sig.rejects, rejectSig{rej.Offset, rej.Length, rej.Reason})
	}
	return sig, nil
}

func chunkEvery(data []byte, n int) [][]byte {
	var out [][]byte
	for off := 0; off < len(data); off += n {
		end := off + n
		if end > len(data) {
			end = len(data)
		}
		out = append(out, data[off:end])
	}
	return out
}
