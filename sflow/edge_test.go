package sflow

import (
	"bytes"
	"encoding/binary"
	"errors"
	"net"
	"testing"
	"time"
)

func TestUnknownStandardRecordFormatSkipped(t *testing.T) {
	// Enterprise 0 but an unimplemented flow format: preserved as a
	// RawRecord while surrounding records still decode.
	dg := &Datagram{
		Version: Version5, AgentAddress: net.ParseIP("10.0.0.1").To4(),
		Samples: []Sample{
			&FlowSample{
				SequenceNum: 1, SourceID: DataSource{Index: 1},
				SamplingRate: 100, SamplePool: 1,
				Records: []FlowRecord{
					&RawRecord{Enterprise: 0, Format: 777, Data: []byte{9, 9, 9, 9}},
					&ExtendedSwitchData{SrcVLAN: 42},
				},
			},
			&CounterSample{
				SequenceNum: 1, SourceID: DataSource{Index: 2},
				Records: []CounterRecord{
					&RawRecord{Enterprise: 0, Format: 888, Data: []byte{1, 1, 1, 1}},
					&EthernetCounters{Dot3StatsFCSErrors: 3},
				},
			},
		},
	}
	payload, err := MarshalDatagram(dg)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := ParseDatagram(payload)
	if err != nil {
		t.Fatal(err)
	}
	flow := decoded.Samples[0].(*FlowSample)
	raw, ok := flow.Records[0].(*RawRecord)
	if !ok || raw.Format != 777 || !bytes.Equal(raw.Data, []byte{9, 9, 9, 9}) {
		t.Fatalf("unknown standard flow record not preserved: %#v", flow.Records[0])
	}
	if _, ok := flow.Records[1].(*ExtendedSwitchData); !ok {
		t.Fatalf("subsequent flow record lost")
	}
	counter := decoded.Samples[1].(*CounterSample)
	if _, ok := counter.Records[1].(*EthernetCounters); !ok {
		t.Fatalf("subsequent counter record lost")
	}
}

func TestMarshalValidation(t *testing.T) {
	if _, err := MarshalDatagram(nil); !errors.Is(err, ErrMalformed) {
		t.Fatalf("nil datagram: %v", err)
	}
	if _, err := MarshalDatagram(&Datagram{Version: 4}); !errors.Is(err, ErrMalformed) {
		t.Fatalf("bad version accepted")
	}
	if _, err := MarshalDatagram(&Datagram{AgentAddress: net.ParseIP("1.1.1.1").To4()}); err != nil {
		t.Fatalf("zero version should default: %v", err)
	}
	if _, err := MarshalDatagram(&Datagram{
		AgentAddress: net.ParseIP("1.1.1.1").To4(),
		Samples:      []Sample{&RawSample{Data: []byte{1, 2, 3}}},
	}); !errors.Is(err, ErrMalformed) {
		t.Fatalf("unaligned raw sample accepted")
	}
}

func TestExpandedFlowEstimatorAndRate(t *testing.T) {
	e := NewRateEstimator()
	dg := func(pool uint32) *Datagram {
		return &Datagram{
			AgentAddress: net.ParseIP("10.1.1.1").To4(),
			UptimeMS:     1000,
			Samples: []Sample{
				&ExpandedFlowSample{
					SequenceNum: 1, SourceID: DataSource{Type: 0, Index: 4},
					SamplingRate: 100, SamplePool: pool,
					Records: []FlowRecord{
						&RawPacketHeader{FrameLength: 1000, HeaderLength: 4, HeaderBytes: make([]byte, 4)},
					},
				},
			},
		}
	}
	first := dg(10)
	if _, ok, err := e.ObserveExpandedFlow(first, first.Samples[0].(*ExpandedFlowSample)); err != nil || ok {
		t.Fatalf("baseline ok=%v err=%v", ok, err)
	}
	second := dg(20)
	est, ok, err := e.ObserveExpandedFlow(second, second.Samples[0].(*ExpandedFlowSample))
	if err != nil || !ok {
		t.Fatalf("estimate ok=%v err=%v", ok, err)
	}
	if est.EstimatedPackets != 1000 || est.EstimatedBytes != 1_000_000 {
		t.Fatalf("estimate = %+v", est)
	}
	key := NewStreamKey(net.ParseIP("10.1.1.1").To4(), 0, DataSource{Index: 4}, KindFlow)
	rate, ok := e.FlowRateSince(key, time.Now().Add(time.Second))
	if !ok {
		t.Fatal("missing flow rate")
	}
	if rate.PacketsPerSec <= 0 || rate.BitsPerSec <= 0 {
		t.Fatalf("non-positive rate: %+v", rate)
	}
}

func TestCounterRateZeroInterval(t *testing.T) {
	delta := CounterDelta{InOctets: 1000, IntervalMS: 0}
	rate := RateOfCounterDelta(delta)
	if rate.InBitsPerSec != 0 || rate.OutBitsPerSec != 0 {
		t.Fatalf("zero interval must yield zero rates: %+v", rate)
	}
}

func TestDropDeltaTracked(t *testing.T) {
	e := NewRateEstimator()
	mk := func(pool, drops uint32) *Datagram {
		return &Datagram{
			AgentAddress: net.ParseIP("10.2.2.2").To4(),
			Samples: []Sample{&FlowSample{
				SourceID: DataSource{Index: 1}, SamplingRate: 10,
				SamplePool: pool, Drops: drops,
			}},
		}
	}
	e.ObserveFlow(mk(1, 5), mk(1, 5).Samples[0].(*FlowSample))
	est, ok, _ := e.ObserveFlow(mk(4, 9), mk(4, 9).Samples[0].(*FlowSample))
	if !ok || est.DropDelta != 4 || est.PoolDelta != 3 {
		t.Fatalf("drop/pool delta = %+v ok=%v", est, ok)
	}
}

func TestNonAlignedRecordLengthRejected(t *testing.T) {
	minimal := &Datagram{
		Version: Version5, AgentAddress: net.ParseIP("10.9.9.9").To4(),
		Samples: []Sample{&FlowSample{
			SourceID: DataSource{Index: 1}, SamplingRate: 10, SamplePool: 1,
			Records: []FlowRecord{&ExtendedSwitchData{SrcVLAN: 1}},
		}},
	}
	payload, err := MarshalDatagram(minimal)
	if err != nil {
		t.Fatal(err)
	}
	// The extended switch record length word sits after the sample and
	// flow body headers; force it to a non-multiple-of-4 value.
	bad := append([]byte{}, payload...)
	recordLenOffset := 72
	binary.BigEndian.PutUint32(bad[recordLenOffset:recordLenOffset+4], 17)
	if _, err := ParseDatagram(bad); !errors.Is(err, ErrMalformed) {
		t.Fatalf("got %v, want malformed for unaligned record length", err)
	}
}
