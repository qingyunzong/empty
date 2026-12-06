package sflow

import (
	"net"
	"testing"
)

func TestSequenceDetectorGapsAndWraps(t *testing.T) {
	d := NewSequenceDetector()
	key := NewStreamKey(net.ParseIP("192.0.2.1"), 0, DataSource{Index: 1}, KindFlow)

	ev := d.Observe(key, 10)
	if ev.Lost != 0 || ev.Expected != 11 {
		t.Fatalf("baseline event = %+v", ev)
	}
	ev = d.Observe(key, 11)
	if ev.Lost != 0 || ev.Duplicate {
		t.Fatalf("in-order event = %+v", ev)
	}
	// Gap of two missing sequence numbers.
	ev = d.Observe(key, 14)
	if ev.Lost != 2 || ev.Expected != 15 {
		t.Fatalf("gap event = %+v", ev)
	}
	// Duplicate of the last value.
	ev = d.Observe(key, 14)
	if !ev.Duplicate || ev.Lost != 0 {
		t.Fatalf("duplicate event = %+v", ev)
	}
	// Old sequence: out of order, no loss counted.
	ev = d.Observe(key, 12)
	if !ev.OutOfOrder {
		t.Fatalf("out-of-order event = %+v", ev)
	}
	// Exact 32-bit wrap: MaxUint32 then 1, with exactly seq 0 missing.
	ev = d.Observe(key, ^uint32(0))
	if ev.Lost != ^uint32(0)-14-1 || ev.Wrapped {
		t.Fatalf("jump-to-max event = %+v", ev)
	}
	ev = d.Observe(key, 1)
	if !ev.Wrapped || ev.Lost != 1 {
		t.Fatalf("wrap event = %+v (want one lost seq 0)", ev)
	}

	report, ok := d.Report(key)
	if !ok {
		t.Fatal("missing report")
	}
	// Received: baseline + 11 + 14 + dup14 + 12 + max + 1 = 7.
	if report.Received != 7 {
		t.Fatalf("received = %d", report.Received)
	}
	// Lost: gap 12,13 (2) + jump 15..max-1 + wrap seq 0 (1).
	wantLost := uint64(2) + uint64(^uint32(0)) - 15 + 1
	if report.LostPackets != wantLost {
		t.Fatalf("lost = %d", report.LostPackets)
	}
	if report.Duplicates != 1 || report.OutOfOrder != 1 || report.Wraps != 1 {
		t.Fatalf("counters = %+v", report)
	}
}

func TestSequenceDetectorKeyIsolation(t *testing.T) {
	d := NewSequenceDetector()
	a := NewStreamKey(net.ParseIP("192.0.2.1"), 0, DataSource{Index: 1}, KindFlow)
	b := NewStreamKey(net.ParseIP("192.0.2.2"), 0, DataSource{Index: 1}, KindFlow)
	c := NewStreamKey(net.ParseIP("192.0.2.1"), 1, DataSource{Index: 1}, KindFlow)
	f := NewStreamKey(net.ParseIP("192.0.2.1"), 0, DataSource{Index: 1}, KindCounter)
	for _, key := range []StreamKey{a, b, c, f} {
		d.Observe(key, 100)
	}
	if len(d.Reports()) != 4 {
		t.Fatalf("tracked streams = %d", len(d.Reports()))
	}
	// A gap on one key must not affect the others.
	ev := d.Observe(a, 110)
	if ev.Lost != 9 {
		t.Fatalf("gap = %d", ev.Lost)
	}
	rb, _ := d.Report(b)
	if rb.LostPackets != 0 || rb.LastSeen != 100 {
		t.Fatalf("key b contaminated: %+v", rb)
	}
}

func TestSequenceObserveDatagram(t *testing.T) {
	dg := sampleDatagram()
	payload, err := MarshalDatagram(dg)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := ParseDatagram(payload)
	if err != nil {
		t.Fatal(err)
	}
	d := NewSequenceDetector()
	events := d.ObserveDatagram(decoded)
	if len(events) != 4 {
		t.Fatalf("events = %d", len(events))
	}
	if events[0].Key.Kind != KindFlow || events[2].Key.Kind != KindCounter {
		t.Fatalf("event kinds = %+v", events)
	}
}

func TestFlowEstimatorWrapAndPrecision(t *testing.T) {
	e := NewRateEstimator()
	dg := func(pool, rate uint32, frameLen int) *Datagram {
		return &Datagram{
			AgentAddress: net.ParseIP("192.0.2.1"),
			SubAgentID:   0,
			UptimeMS:     1000,
			Samples: []Sample{
				&FlowSample{
					SequenceNum: 1, SourceID: DataSource{Index: 9},
					SamplingRate: rate, SamplePool: pool,
					Records: []FlowRecord{
						&RawPacketHeader{FrameLength: uint32(frameLen), HeaderLength: 4, HeaderBytes: make([]byte, 4)},
					},
				},
			},
		}
	}
	first := dg(100, 1000, 1500)
	if _, ok, err := e.ObserveFlow(first, first.Samples[0].(*FlowSample)); err != nil || ok {
		t.Fatalf("baseline: ok=%v err=%v", ok, err)
	}
	// Second sample: pool grows by 50 (50,000 estimated packets).
	second := dg(150, 1000, 1500)
	est, ok, err := e.ObserveFlow(second, second.Samples[0].(*FlowSample))
	if err != nil || !ok {
		t.Fatalf("estimate: ok=%v err=%v", ok, err)
	}
	if est.PoolDelta != 50 || est.EstimatedPackets != 50_000 {
		t.Fatalf("packet estimate = %+v", est)
	}
	if est.EstimatedBytes != 50_000*1500 || est.MeanFrameLen != 1500 {
		t.Fatalf("byte estimate = %+v", est)
	}
	// Zero sampling rate must be rejected.
	bad := dg(160, 0, 1500)
	if _, _, err := e.ObserveFlow(bad, bad.Samples[0].(*FlowSample)); err == nil {
		t.Fatal("zero sampling rate accepted")
	}

	// Wrap the 32-bit sample pool from MaxUint32-9 to 40: modular
	// distance is exactly 50 with no overflow in the estimate.
	wrapA := dg(^uint32(0)-9, 2000, 1000)
	wrapA.Samples[0].(*FlowSample).SamplingRate = 2000
	if _, ok, _ := e.ObserveFlow(wrapA, wrapA.Samples[0].(*FlowSample)); !ok {
		// First observation against a fresh key path below; here key
		// already initialized so ok must be true.
		t.Fatal("expected estimate before wrap pair")
	}
	wrapB := dg(40, 2000, 1000)
	est, ok, _ = e.ObserveFlow(wrapB, wrapB.Samples[0].(*FlowSample))
	if !ok || !est.Wrapped {
		t.Fatalf("wrap not detected: %+v ok=%v", est, ok)
	}
	if est.PoolDelta != 50 {
		t.Fatalf("modular pool delta = %d, want 50", est.PoolDelta)
	}
	if est.EstimatedPackets != 100_000 {
		t.Fatalf("wrapped packet estimate = %d", est.EstimatedPackets)
	}
	if est.EstimatedBytes != 100_000*1000 {
		t.Fatalf("wrapped byte estimate = %d", est.EstimatedBytes)
	}
}

func TestCounterEstimator64BitWrap(t *testing.T) {
	e := NewRateEstimator()
	source := DataSource{Index: 3}
	mk := func(inOctets, outOctets uint64, inPkts, outPkts uint32, uptime uint32) *Datagram {
		return &Datagram{
			AgentAddress: net.ParseIP("192.0.2.1"),
			UptimeMS:     uptime,
			Samples: []Sample{
				&CounterSample{
					SourceID: source,
					Records: []CounterRecord{
						&GenericInterfaceCounters{
							IfInOctets:     inOctets,
							IfOutOctets:    outOctets,
							IfInUcastPkts:  inPkts,
							IfOutUcastPkts: outPkts,
						},
					},
				},
			},
		}
	}
	base := mk(^uint64(0)-999, 1000, ^uint32(0)-9, 50, 5000)
	if _, ok := e.ObserveCounter(base, source, base.Samples[0].(*CounterSample).Records[0].(*GenericInterfaceCounters)); ok {
		t.Fatal("baseline unexpectedly produced a delta")
	}
	next := mk(500, 2000, 40, 60, 6000)
	delta, ok := e.ObserveCounter(next, source, next.Samples[0].(*CounterSample).Records[0].(*GenericInterfaceCounters))
	if !ok {
		t.Fatal("missing counter delta")
	}
	// InOctets moved from MaxUint64-999 forward by 1500 (1000 to wrap,
	// then 500); modular arithmetic yields exactly 1500.
	if delta.InOctets != 1500 {
		t.Fatalf("in octets delta = %d", delta.InOctets)
	}
	if delta.OutOctets != 1000 {
		t.Fatalf("out octets delta = %d", delta.OutOctets)
	}
	if delta.InPackets != 50 { // (max-9) -> 40 across the 32-bit wrap
		t.Fatalf("in packet delta = %d", delta.InPackets)
	}
	if delta.OutPackets != 10 || !delta.Wrapped64 || !delta.Wrapped32 {
		t.Fatalf("packet/wrap flags = %+v", delta)
	}
	if delta.IntervalMS != 1000 {
		t.Fatalf("interval = %d", delta.IntervalMS)
	}

	rates := RateOfCounterDelta(delta)
	if rates.InBitsPerSec != 1500*8 {
		t.Fatalf("in bps = %f", rates.InBitsPerSec)
	}
	if rates.OutBitsPerSec != 1000*8 || rates.InPPS != 50 || rates.OutPPS != 10 {
		t.Fatalf("rates = %+v", rates)
	}
}

func TestObserveDatagramIntegration(t *testing.T) {
	e := NewRateEstimator()
	d := NewSequenceDetector()
	dg := sampleDatagram()
	payload, err := MarshalDatagram(dg)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := ParseDatagram(payload)
	if err != nil {
		t.Fatal(err)
	}
	if flows, counters := e.ObserveDatagram(decoded); len(flows) != 0 || len(counters) != 0 {
		t.Fatalf("baseline should be empty: %d %d", len(flows), len(counters))
	}
	if len(d.ObserveDatagram(decoded)) != 4 {
		t.Fatal("sequence events missing")
	}
	// Advance pools and counters to get deltas on the second pass.
	for _, sample := range decoded.Samples {
		switch s := sample.(type) {
		case *FlowSample:
			s.SamplePool += 100
		case *ExpandedFlowSample:
			s.SamplePool += 200
		case *CounterSample:
			for _, rec := range s.Records {
				if g, ok := rec.(*GenericInterfaceCounters); ok {
					g.IfInOctets += 1000
					g.IfOutOctets += 2000
				}
			}
		}
	}
	decoded.UptimeMS += 1000
	flows, counters := e.ObserveDatagram(decoded)
	if len(flows) != 2 || len(counters) != 1 {
		t.Fatalf("deltas = flows %d counters %d", len(flows), len(counters))
	}
	if flows[0].EstimatedPackets != 100*1000 {
		t.Fatalf("flow estimate = %+v", flows[0])
	}
	if counters[0].InOctets != 1000 || counters[0].OutOctets != 2000 {
		t.Fatalf("counter delta = %+v", counters[0])
	}
}
