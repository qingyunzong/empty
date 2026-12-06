package sflow

import (
	"sync"
	"time"
)

// modDelta32 returns the modular distance from prev to cur for a
// 32-bit counter, correctly handling a single wrap at 2^32.
func modDelta32(prev, cur uint32) uint32 { return cur - prev }

// modDelta64 returns the modular distance from prev to cur for a
// 64-bit counter, correctly handling a single wrap at 2^64.
func modDelta64(prev, cur uint64) uint64 { return cur - prev }

// FlowEstimate is the unbiased expansion of one 1-in-N flow sample
// relative to the previous observation of the same data source.
type FlowEstimate struct {
	Key              StreamKey
	PoolDelta        uint32 // observed sample_pool growth (mod 2^32)
	SampleCount      int    // raw packet records in this sample
	SamplingRate     uint32
	EstimatedPackets uint64 // PoolDelta * SamplingRate
	EstimatedBytes   uint64 // packet estimate scaled by mean frame length
	MeanFrameLen     float64
	Wrapped          bool
	DropDelta        uint32 // growth of the drop counter (mod 2^32)
}

// CounterDelta is the modular growth of interface counters between two
// counter samples.
type CounterDelta struct {
	Key        StreamKey
	InOctets   uint64
	OutOctets  uint64
	InPackets  uint32
	OutPackets uint32
	InErrors   uint32
	OutErrors  uint32
	Wrapped64  bool   // a 64-bit octet counter wrapped or was reset
	Wrapped32  bool   // a 32-bit packet counter wrapped
	IntervalMS uint32 // agent uptime span between observations
}

// FlowRate is a per-second rate derived from cumulative FlowEstimates.
type FlowRate struct {
	Key           StreamKey
	PacketsPerSec float64
	BitsPerSec    float64
	Interval      time.Duration
}

// CounterRate is a per-second rate derived from counter deltas.
type CounterRate struct {
	Key           StreamKey
	InBitsPerSec  float64
	OutBitsPerSec float64
	InPPS         float64
	OutPPS        float64
	Interval      time.Duration
}

type flowState struct {
	pool        uint32
	drops       uint32
	uptimeMS    uint32
	totalPkts   uint64
	totalBytes  uint64
	windowStart time.Time
	init        bool
}

type counterState struct {
	inOctets  uint64
	outOctets uint64
	inPkts    uint32
	outPkts   uint32
	inErrors  uint32
	outErrors uint32
	uptimeMS  uint32
	seenAt    time.Time
	init      bool
}

// RateEstimator converts sampled sFlow data into unbiased traffic
// estimates. It is safe for concurrent use.
type RateEstimator struct {
	mu       sync.Mutex
	flows    map[StreamKey]*flowState
	counters map[StreamKey]*counterState
}

// NewRateEstimator creates an empty estimator.
func NewRateEstimator() *RateEstimator {
	return &RateEstimator{
		flows:    make(map[StreamKey]*flowState),
		counters: make(map[StreamKey]*counterState),
	}
}

// ObserveFlow expands one flow sample against the previous sample_pool
// reading for its (AgentIP, SubAgentID, DataSource) key. The first
// observation establishes the baseline and returns ok == false. A zero
// sampling rate is rejected.
func (e *RateEstimator) ObserveFlow(dg *Datagram, sample *FlowSample) (FlowEstimate, bool, error) {
	return e.observeFlow(dg, sample.SequenceNum, sample.SourceID, sample.SamplingRate,
		sample.SamplePool, sample.Drops, sample.Records)
}

// ObserveExpandedFlow is the expanded variant of ObserveFlow.
func (e *RateEstimator) ObserveExpandedFlow(dg *Datagram, sample *ExpandedFlowSample) (FlowEstimate, bool, error) {
	return e.observeFlow(dg, sample.SequenceNum, sample.SourceID, sample.SamplingRate,
		sample.SamplePool, sample.Drops, sample.Records)
}

func (e *RateEstimator) observeFlow(dg *Datagram, _ uint32, source DataSource, rate, pool, drops uint32,
	records []FlowRecord) (FlowEstimate, bool, error) {
	if rate == 0 {
		return FlowEstimate{}, false, malformed("sampling rate must be non-zero")
	}
	key := NewStreamKey(dg.AgentAddress, dg.SubAgentID, source, KindFlow)
	e.mu.Lock()
	defer e.mu.Unlock()

	st := e.flows[key]
	if st == nil {
		st = &flowState{windowStart: time.Now()}
		e.flows[key] = st
	}
	if !st.init {
		st.init = true
		st.pool, st.drops, st.uptimeMS = pool, drops, dg.UptimeMS
		return FlowEstimate{Key: key, SamplingRate: rate}, false, nil
	}

	poolDelta := modDelta32(st.pool, pool)
	dropDelta := modDelta32(st.drops, drops)
	wrapped := pool < st.pool
	var frameSum uint64
	var frameCount int
	for _, record := range records {
		if raw, ok := record.(*RawPacketHeader); ok {
			frameSum += uint64(raw.FrameLength)
			frameCount++
		}
	}
	var mean float64
	if frameCount > 0 {
		mean = float64(frameSum) / float64(frameCount)
	}
	packetEstimate := uint64(poolDelta) * uint64(rate)
	byteEstimate := uint64(float64(packetEstimate) * mean)

	st.pool, st.drops, st.uptimeMS = pool, drops, dg.UptimeMS
	st.totalPkts += packetEstimate
	st.totalBytes += byteEstimate

	return FlowEstimate{
		Key:              key,
		PoolDelta:        poolDelta,
		SampleCount:      frameCount,
		SamplingRate:     rate,
		EstimatedPackets: packetEstimate,
		EstimatedBytes:   byteEstimate,
		MeanFrameLen:     mean,
		Wrapped:          wrapped,
		DropDelta:        dropDelta,
	}, true, nil
}

// ObserveCounter computes modular counter growth against the previous
// counter sample for its key. The first observation establishes the
// baseline and returns ok == false.
func (e *RateEstimator) ObserveCounter(dg *Datagram, source DataSource, counters *GenericInterfaceCounters) (CounterDelta, bool) {
	key := NewStreamKey(dg.AgentAddress, dg.SubAgentID, source, KindCounter)
	e.mu.Lock()
	defer e.mu.Unlock()

	st := e.counters[key]
	if st == nil {
		st = &counterState{}
		e.counters[key] = st
	}
	inPkts := counters.IfInUcastPkts + counters.IfInMulticastPkts + counters.IfInBroadcastPkts
	outPkts := counters.IfOutUcastPkts + counters.IfOutMulticastPkts + counters.IfOutBroadcastPkts
	if !st.init {
		st.init = true
		*st = counterState{
			inOctets:  counters.IfInOctets,
			outOctets: counters.IfOutOctets,
			inPkts:    inPkts,
			outPkts:   outPkts,
			inErrors:  counters.IfInErrors,
			outErrors: counters.IfOutErrors,
			uptimeMS:  dg.UptimeMS,
			seenAt:    time.Now(),
			init:      true,
		}
		return CounterDelta{Key: key}, false
	}

	delta := CounterDelta{
		Key:        key,
		InOctets:   modDelta64(st.inOctets, counters.IfInOctets),
		OutOctets:  modDelta64(st.outOctets, counters.IfOutOctets),
		InPackets:  modDelta32(st.inPkts, inPkts),
		OutPackets: modDelta32(st.outPkts, outPkts),
		InErrors:   modDelta32(st.inErrors, counters.IfInErrors),
		OutErrors:  modDelta32(st.outErrors, counters.IfOutErrors),
		IntervalMS: modDelta32(st.uptimeMS, dg.UptimeMS),
	}
	delta.Wrapped64 = counters.IfInOctets < st.inOctets || counters.IfOutOctets < st.outOctets
	delta.Wrapped32 = inPkts < st.inPkts || outPkts < st.outPkts

	st.inOctets, st.outOctets = counters.IfInOctets, counters.IfOutOctets
	st.inPkts, st.outPkts = inPkts, outPkts
	st.inErrors, st.outErrors = counters.IfInErrors, counters.IfOutErrors
	st.uptimeMS, st.seenAt = dg.UptimeMS, time.Now()
	return delta, true
}

// FlowRateSince returns the per-second flow rate accumulated since the
// key's first observation, measured over wall-clock time.
func (e *RateEstimator) FlowRateSince(key StreamKey, now time.Time) (FlowRate, bool) {
	e.mu.Lock()
	defer e.mu.Unlock()
	st, ok := e.flows[key]
	if !ok || !st.init {
		return FlowRate{Key: key}, false
	}
	elapsed := now.Sub(st.windowStart).Seconds()
	if elapsed <= 0 {
		return FlowRate{Key: key, Interval: now.Sub(st.windowStart)}, true
	}
	return FlowRate{
		Key:           key,
		PacketsPerSec: float64(st.totalPkts) / elapsed,
		BitsPerSec:    float64(st.totalBytes) * 8 / elapsed,
		Interval:      now.Sub(st.windowStart),
	}, true
}

// RateOfCounterDelta converts a counter delta and the agent uptime interval
// into per-second rates.
func RateOfCounterDelta(delta CounterDelta) CounterRate {
	seconds := float64(delta.IntervalMS) / 1000
	if seconds <= 0 {
		return CounterRate{Key: delta.Key}
	}
	return CounterRate{
		Key:           delta.Key,
		InBitsPerSec:  float64(delta.InOctets) * 8 / seconds,
		OutBitsPerSec: float64(delta.OutOctets) * 8 / seconds,
		InPPS:         float64(delta.InPackets) / seconds,
		OutPPS:        float64(delta.OutPackets) / seconds,
		Interval:      time.Duration(delta.IntervalMS) * time.Millisecond,
	}
}

// ObserveDatagram feeds every flow and counter sample in a datagram
// through the estimator and returns the produced flow estimates and
// counter deltas (baseline-only observations are omitted).
func (e *RateEstimator) ObserveDatagram(dg *Datagram) ([]FlowEstimate, []CounterDelta) {
	var flows []FlowEstimate
	var counters []CounterDelta
	for _, sample := range dg.Samples {
		switch s := sample.(type) {
		case *FlowSample:
			if est, ok, err := e.ObserveFlow(dg, s); err == nil && ok {
				flows = append(flows, est)
			}
		case *ExpandedFlowSample:
			if est, ok, err := e.ObserveExpandedFlow(dg, s); err == nil && ok {
				flows = append(flows, est)
			}
		case *CounterSample:
			for _, rec := range s.Records {
				if generic, ok := rec.(*GenericInterfaceCounters); ok {
					if delta, ok := e.ObserveCounter(dg, s.SourceID, generic); ok {
						counters = append(counters, delta)
					}
				}
			}
		case *ExpandedCounterSample:
			for _, rec := range s.Records {
				if generic, ok := rec.(*GenericInterfaceCounters); ok {
					if delta, ok := e.ObserveCounter(dg, s.SourceID, generic); ok {
						counters = append(counters, delta)
					}
				}
			}
		}
	}
	return flows, counters
}
