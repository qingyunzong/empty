package sflow

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math"
	"net"
	"testing"
)

func sampleDatagram() *Datagram {
	return &Datagram{
		Version:      Version5,
		AgentAddress: net.ParseIP("192.0.2.10").To4(),
		SubAgentID:   7,
		SequenceNum:  42,
		UptimeMS:     123456,
		Samples: []Sample{
			&FlowSample{
				SequenceNum:  100,
				SourceID:     DataSource{Type: 0, Index: 5},
				SamplingRate: 1000,
				SamplePool:   900000,
				Drops:        3,
				InputIf:      10,
				OutputIf:     20,
				Records: []FlowRecord{
					&RawPacketHeader{
						HeaderProtocol: HeaderProtoEthernet,
						FrameLength:    1518,
						Stripped:       0,
						HeaderLength:   17, // intentionally not a multiple of 4
						HeaderBytes:    bytes.Repeat([]byte{0xab}, 17),
					},
					&ExtendedSwitchData{SrcVLAN: 100, SrcPriority: 1, DstVLAN: 200, DstPriority: 2},
					&ExtendedRouterData{NextHop: net.ParseIP("198.51.100.1"), SrcPrefixLen: 24, DstPrefixLen: 30},
					&RawRecord{Enterprise: 4242, Format: 9, Data: []byte{1, 2, 3, 4, 5, 6, 7, 8}},
				},
			},
			&ExpandedFlowSample{
				SequenceNum:  101,
				SourceID:     DataSource{Type: 0, Index: 6},
				SamplingRate: 500,
				SamplePool:   45000,
				Drops:        0,
				InputIf:      11,
				OutputIf:     22,
				Records: []FlowRecord{
					&RawPacketHeader{
						HeaderProtocol: HeaderProtoEthernet,
						FrameLength:    256,
						Stripped:       4,
						HeaderLength:   32,
						HeaderBytes:    bytes.Repeat([]byte{0xcd}, 32),
					},
				},
			},
			&CounterSample{
				SequenceNum: 55,
				SourceID:    DataSource{Type: 0, Index: 7},
				Records: []CounterRecord{
					&GenericInterfaceCounters{
						IfIndex: 7, IfType: 6, IfSpeed: 100_000_000_000,
						IfDirection: 1, IfStatus: 3,
						IfInOctets:         1_234_567_890_111,
						IfInUcastPkts:      100,
						IfInMulticastPkts:  10,
						IfInBroadcastPkts:  5,
						IfInDiscards:       2,
						IfInErrors:         1,
						IfInUnknownProtos:  0,
						IfOutOctets:        9_876_543_210_000,
						IfOutUcastPkts:     200,
						IfOutMulticastPkts: 20,
						IfOutBroadcastPkts: 6,
						IfOutDiscards:      3,
						IfOutErrors:        4,
						IfPromiscuousMode:  0,
					},
					&EthernetCounters{
						Dot3StatsAlignmentErrors: 9, Dot3StatsFCSErrors: 8,
						Dot3StatsFrameTooLongs: 7, Dot3HCStatsSymbolErrors: 6,
					},
					&RawRecord{Enterprise: 999, Format: 300, Data: []byte{0xde, 0xad, 0xbe, 0xef}},
				},
			},
			&ExpandedCounterSample{
				SequenceNum: 56,
				SourceID:    DataSource{Type: 0, Index: 8},
				Records: []CounterRecord{
					&EthernetCounters{Dot3StatsFCSErrors: 12},
				},
			},
		},
	}
}

func TestRoundTripMixedSamples(t *testing.T) {
	original := sampleDatagram()
	payload, err := MarshalDatagram(original)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	if len(payload)%4 != 0 {
		t.Fatalf("payload not 4-byte aligned: %d", len(payload))
	}
	decoded, err := ParseDatagram(payload)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if decoded.Version != Version5 {
		t.Fatalf("version = %d", decoded.Version)
	}
	if !decoded.AgentAddress.Equal(original.AgentAddress) {
		t.Fatalf("agent = %s", decoded.AgentAddress)
	}
	if decoded.SubAgentID != 7 || decoded.SequenceNum != 42 || decoded.UptimeMS != 123456 {
		t.Fatalf("datagram header mismatch: %+v", decoded)
	}
	if len(decoded.Samples) != 4 {
		t.Fatalf("samples = %d", len(decoded.Samples))
	}
	canonical, err := MarshalDatagram(decoded)
	if err != nil {
		t.Fatalf("canonical marshal: %v", err)
	}
	if !bytes.Equal(payload, canonical) {
		t.Fatalf("decoded datagram does not re-encode identically")
	}
	assertSamplesEqual(t, original.Samples, decoded.Samples)

	// Canonical encoding: re-marshalling the decoded datagram must
	// reproduce the identical byte sequence.
	reencoded, err := MarshalDatagram(decoded)
	if err != nil {
		t.Fatalf("re-marshal: %v", err)
	}
	if !bytes.Equal(payload, reencoded) {
		t.Fatalf("encoding not canonical (%d vs %d bytes)", len(payload), len(reencoded))
	}
}

func assertSamplesEqual(t *testing.T, want, got []Sample) {
	t.Helper()
	if len(want) != len(got) {
		t.Fatalf("sample count = %d, want %d", len(got), len(want))
	}
	for i := range want {
		wantWire, err := marshalSampleWire(want[i])
		if err != nil {
			t.Fatalf("want wire %d: %v", i, err)
		}
		gotWire, err := marshalSampleWire(got[i])
		if err != nil {
			t.Fatalf("got wire %d: %v", i, err)
		}
		if !bytes.Equal(wantWire, gotWire) {
			t.Fatalf("sample %d wire mismatch\nwant %x\n got %x", i, wantWire, gotWire)
		}
	}
}

func marshalSampleWire(sample Sample) ([]byte, error) {
	w := &xdrWriter{}
	if err := marshalSample(w, sample); err != nil {
		return nil, err
	}
	return w.buf, nil
}

func TestIPv6AgentRoundTrip(t *testing.T) {
	dg := &Datagram{
		Version:      Version5,
		AgentAddress: net.ParseIP("2001:db8::1"),
		SequenceNum:  1,
		Samples: []Sample{
			&ExpandedFlowSample{
				SequenceNum: 1, SourceID: DataSource{Type: 0, Index: 1},
				SamplingRate: 10, SamplePool: 10,
				Records: []FlowRecord{
					&ExtendedRouterData{NextHop: net.ParseIP("2001:db8::feed"), SrcPrefixLen: 64},
				},
			},
		},
	}
	payload, err := MarshalDatagram(dg)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	decoded, err := ParseDatagram(payload)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if !decoded.AgentAddress.Equal(net.ParseIP("2001:db8::1")) {
		t.Fatalf("agent = %s", decoded.AgentAddress)
	}
	router := decoded.Samples[0].(*ExpandedFlowSample).Records[0].(*ExtendedRouterData)
	if !router.NextHop.Equal(net.ParseIP("2001:db8::feed")) {
		t.Fatalf("next hop = %s", router.NextHop)
	}
}

func TestUnknownEnterpriseRecordsSkipped(t *testing.T) {
	dg := sampleDatagram()
	payload, err := MarshalDatagram(dg)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	decoded, err := ParseDatagram(payload)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}

	// Nested unknown flow record preserved while following records parse.
	flow := decoded.Samples[0].(*FlowSample)
	raw, ok := flow.Records[3].(*RawRecord)
	if !ok {
		t.Fatalf("record type = %T", flow.Records[3])
	}
	if raw.Enterprise != 4242 || raw.Format != 9 || !bytes.Equal(raw.Data, []byte{1, 2, 3, 4, 5, 6, 7, 8}) {
		t.Fatalf("unknown flow record not preserved: %+v", raw)
	}
	if _, ok := flow.Records[2].(*ExtendedRouterData); !ok {
		t.Fatalf("record after unknown one not parsed: %T", flow.Records[2])
	}

	// Nested unknown counter record preserved.
	counter := decoded.Samples[2].(*CounterSample)
	cr, ok := counter.Records[2].(*RawRecord)
	if !ok || cr.Enterprise != 999 {
		t.Fatalf("unknown counter record not preserved: %T %+v", counter.Records[2], cr)
	}
	if _, ok := counter.Records[0].(*GenericInterfaceCounters); !ok {
		t.Fatalf("generic counters lost: %T", counter.Records[0])
	}
}

func TestUnknownTopLevelSampleSkipped(t *testing.T) {
	dg := sampleDatagram()
	payload, err := MarshalDatagram(dg)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	// Inject a non-zero enterprise sample header word (enterprise 5,
	// format 1) with an 8-byte body between the datagram header and the
	// existing first sample.
	var head bytes.Buffer
	head.Write(payload[:24]) // datagram header through the count word (offset 20..24)
	head.Write(uint32Bytes(5))
	head.Write(uint32Bytes(PackEnterpriseFormat(5, 1)))
	head.Write(uint32Bytes(8))
	head.Write([]byte{1, 2, 3, 4, 5, 6, 7, 8})
	head.Write(payload[28:]) // original samples begin at offset 28
	patched := head.Bytes()

	decoded, err := ParseDatagram(patched)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if len(decoded.Samples) != 5 {
		t.Fatalf("samples = %d", len(decoded.Samples))
	}
	unknown, ok := decoded.Samples[0].(*RawSample)
	if !ok || unknown.Format != PackEnterpriseFormat(5, 1) {
		t.Fatalf("unknown sample not preserved: %T %+v", decoded.Samples[0], unknown)
	}
	if _, ok := decoded.Samples[1].(*FlowSample); !ok {
		t.Fatalf("parsing did not continue after unknown sample: %T", decoded.Samples[1])
	}
}

func TestPackUnpackEnterpriseFormat(t *testing.T) {
	cases := []struct {
		enterprise, format uint32
	}{
		{0, 1}, {0, 4095}, {1, 0}, {1048575, 4095}, {4242, 9},
	}
	for _, tc := range cases {
		word := PackEnterpriseFormat(tc.enterprise, tc.format)
		ent, fmt := UnpackEnterpriseFormat(word)
		if ent != tc.enterprise || fmt != tc.format {
			t.Fatalf("pack/unpack (%d,%d) -> (%d,%d)", tc.enterprise, tc.format, ent, fmt)
		}
	}
	// Enterprise 0 format fields must stay in the low 12 bits.
	if ent, _ := UnpackEnterpriseFormat(PackEnterpriseFormat(0, FlowExtendedSwitch)); ent != 0 {
		t.Fatalf("enterprise extracted for standard record")
	}
	if _, f := UnpackEnterpriseFormat(PackEnterpriseFormat(0, 1001)); f != 1001 {
		t.Fatalf("format = %d", f)
	}
}

func TestDataSourcePacking(t *testing.T) {
	ds := DataSource{Type: 7, Index: 0x00abcdef}
	round := DecodeDataSource(ds.Encode())
	if round != ds {
		t.Fatalf("data source round trip = %+v", round)
	}
	if DecodeDataSource(0x05000009) != (DataSource{Type: 5, Index: 9}) {
		t.Fatalf("decode source_id failed")
	}
}

func TestMalformedDatagrams(t *testing.T) {
	good, err := MarshalDatagram(sampleDatagram())
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	cases := []struct {
		name    string
		payload []byte
		want    error
	}{
		{"empty", nil, ErrTruncated},
		{"short header", good[:10], ErrTruncated},
		{"bad version", mutate(good, 0, uint32(4)), ErrMalformed},
		{"bad address type", mutate(good, 4, uint32(99)), ErrMalformed},
		{"sample count overflow", mutate(good, 24, math.MaxUint32), ErrTruncated},
		{"truncated sample length", append(append([]byte{}, good[:32]...), 0, 0), ErrTruncated},
		{"sample length overrun", good[:len(good)-4], ErrTruncated},
		{"sample length unaligned", mutate(good, 32, binary.BigEndian.Uint32(good[32:36])+1), ErrMalformed},
		{"trailing garbage", append(append([]byte{}, good...), 0, 0, 0, 0), ErrMalformed},
		{"payload cuts record", good[:len(good)-8], ErrTruncated},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, err := ParseDatagram(tc.payload)
			if !errors.Is(err, tc.want) {
				t.Fatalf("got %v, want %v", err, tc.want)
			}
		})
	}
}

func TestRecordBoundaryDefense(t *testing.T) {
	minimal := &Datagram{
		Version:      Version5,
		AgentAddress: net.ParseIP("192.0.2.1").To4(),
		Samples: []Sample{
			&FlowSample{
				SequenceNum:  1,
				SourceID:     DataSource{Index: 1},
				SamplingRate: 10,
				SamplePool:   10,
				Records: []FlowRecord{
					&RawPacketHeader{
						HeaderProtocol: HeaderProtoEthernet,
						FrameLength:    64,
						HeaderLength:   4,
						HeaderBytes:    []byte{1, 2, 3, 4},
					},
				},
			},
		},
	}
	good, err := MarshalDatagram(minimal)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	// Sample header occupies offsets 28..36 (format at 28, length at
	// 32); the eight flow body words span 36..68. The first record's
	// format word is at 68 and its length word at 72.
	recordHeaderOffset := 68
	offset := 72
	declared := binary.BigEndian.Uint32(good[offset : offset+4])
	t.Run("record length overrun", func(t *testing.T) {
		// The single record fills the sample body; inflating its length
		// pushes the bounded sub-reader past the sample container.
		bad := mutate(good, offset, declared+uint32(4))
		if _, err := ParseDatagram(bad); !errors.Is(err, ErrTruncated) {
			t.Fatalf("got %v, want truncation", err)
		}
	})
	t.Run("record length unaligned", func(t *testing.T) {
		bad := mutate(good, offset, declared+1)
		if _, err := ParseDatagram(bad); !errors.Is(err, ErrMalformed) {
			t.Fatalf("got %v, want malformed", err)
		}
	})
	t.Run("record length aligned but oversized within sample", func(t *testing.T) {
		// Same defense with a larger aligned overrun.
		bad := mutate(good, offset, declared+uint32(8))
		if _, err := ParseDatagram(bad); !errors.Is(err, ErrTruncated) {
			t.Fatalf("got %v, want truncation", err)
		}
	})
	t.Run("record enterprise format stays packed", func(t *testing.T) {
		word := binary.BigEndian.Uint32(good[recordHeaderOffset : recordHeaderOffset+4])
		ent, format := UnpackEnterpriseFormat(word)
		if ent != 0 || format != FlowRawPacketHeader {
			t.Fatalf("packed header = enterprise %d format %d", ent, format)
		}
	})
}

func uint32Bytes(v uint32) []byte {
	b := make([]byte, 4)
	binary.BigEndian.PutUint32(b, v)
	return b
}

func mutate(payload []byte, offset int, value uint32) []byte {
	out := append([]byte{}, payload...)
	binary.BigEndian.PutUint32(out[offset:offset+4], value)
	return out
}

func TestRawHeaderOpaquePaddingDefense(t *testing.T) {
	good, err := MarshalDatagram(sampleDatagram())
	if err != nil {
		t.Fatal(err)
	}
	// Cut one byte off the final payload: the 17-byte opaque's padding
	// tail becomes incomplete inside its bounded record.
	if _, err := ParseDatagram(good[:len(good)-1]); !errors.Is(err, ErrTruncated) {
		t.Fatalf("got %v, want truncation", err)
	}
}
