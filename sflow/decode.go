package sflow

import (
	"fmt"
)

// ParseDatagram decodes one sFlow v5 UDP payload. It rejects any
// structure whose declared length exceeds its enclosing container or
// the payload boundary, enforces 4-byte alignment of all declared
// lengths, validates the version and address family, and safely skips
// unknown enterprise records by their declared length.
func ParseDatagram(payload []byte) (*Datagram, error) {
	r := &xdrReader{buf: payload}
	dg := &Datagram{}

	version, err := r.u32()
	if err != nil {
		return nil, err
	}
	if version != Version5 {
		return nil, malformed("unsupported sFlow version %d", version)
	}
	dg.Version = version

	if dg.AgentAddress, err = r.address(); err != nil {
		return nil, err
	}
	if dg.SubAgentID, err = r.u32(); err != nil {
		return nil, err
	}
	if dg.SequenceNum, err = r.u32(); err != nil {
		return nil, err
	}
	if dg.UptimeMS, err = r.u32(); err != nil {
		return nil, err
	}

	count, err := r.u32()
	if err != nil {
		return nil, err
	}
	// A count larger than the remaining words cannot possibly be
	// satisfied; each sample needs at least one 4-byte word.
	if uint64(count) > uint64(r.remaining()/4) {
		return nil, truncated()
	}
	dg.Samples = make([]Sample, 0, count)
	for i := uint32(0); i < count; i++ {
		sample, err := parseSample(r)
		if err != nil {
			return nil, fmt.Errorf("sample %d: %w", i, err)
		}
		dg.Samples = append(dg.Samples, sample)
	}
	if r.remaining() != 0 {
		return nil, malformed("trailing %d bytes after datagram", r.remaining())
	}
	return dg, nil
}

func parseSample(r *xdrReader) (Sample, error) {
	formatWord, err := r.u32()
	if err != nil {
		return nil, err
	}
	enterprise, format := UnpackEnterpriseFormat(formatWord)
	if enterprise != 0 {
		// Unknown enterprise-level sample: preserve the body and keep
		// parsing the remaining samples.
		body, err := alignedBody(r)
		if err != nil {
			return nil, err
		}
		return &RawSample{Format: formatWord, Data: body}, nil
	}
	body, err := alignedBody(r)
	if err != nil {
		return nil, err
	}
	sr := &xdrReader{buf: body}

	var sample Sample
	switch format {
	case SampleFlow:
		sample, err = parseStandardFlowSample(sr)
	case SampleExpandedFlow:
		sample, err = parseExpandedFlowSample(sr)
	case SampleCounter:
		sample, err = parseStandardCounterSample(sr)
	case SampleExpandedCount:
		sample, err = parseExpandedCounterSample(sr)
	default:
		sample = &RawSample{Format: formatWord, Data: body}
	}
	if err != nil {
		return nil, err
	}
	if sr.remaining() != 0 {
		return nil, malformed("sample format %d has %d unconsumed bytes", format, sr.remaining())
	}
	return sample, nil
}

// alignedBody reads a sample/record length and bounds a sub-reader to
// exactly that many bytes, enforcing 4-byte XDR alignment.
func alignedBody(r *xdrReader) ([]byte, error) {
	length, err := r.u32()
	if err != nil {
		return nil, err
	}
	if length%4 != 0 {
		return nil, malformed("declared length %d is not 4-byte aligned", length)
	}
	return r.bytes(int(length))
}

func parseStandardFlowSample(sr *xdrReader) (*FlowSample, error) {
	seq, err := sr.u32()
	if err != nil {
		return nil, err
	}
	packed, err := sr.u32()
	if err != nil {
		return nil, err
	}
	source := DecodeDataSource(packed)
	rate, err := sr.u32()
	if err != nil {
		return nil, err
	}
	pool, err := sr.u32()
	if err != nil {
		return nil, err
	}
	drops, err := sr.u32()
	if err != nil {
		return nil, err
	}
	inputIf, err := sr.u32()
	if err != nil { // input interface
		return nil, err
	}
	outputIf, err := sr.u32()
	if err != nil { // output interface
		return nil, err
	}
	recordCount, err := sr.u32()
	if err != nil {
		return nil, err
	}
	records, err := parseFlowRecords(sr, recordCount)
	if err != nil {
		return nil, err
	}
	return &FlowSample{
		SequenceNum:  seq,
		SourceID:     source,
		SamplingRate: rate,
		SamplePool:   pool,
		Drops:        drops,
		InputIf:      inputIf,
		OutputIf:     outputIf,
		Records:      records,
	}, nil
}

func parseExpandedFlowSample(sr *xdrReader) (*ExpandedFlowSample, error) {
	seq, err := sr.u32()
	if err != nil {
		return nil, err
	}
	sourceType, err := sr.u32()
	if err != nil {
		return nil, err
	}
	sourceIndex, err := sr.u32()
	if err != nil {
		return nil, err
	}
	rate, err := sr.u32()
	if err != nil {
		return nil, err
	}
	pool, err := sr.u32()
	if err != nil {
		return nil, err
	}
	drops, err := sr.u32()
	if err != nil {
		return nil, err
	}
	inputIf, err := sr.u32()
	if err != nil {
		return nil, err
	}
	outputIf, err := sr.u32()
	if err != nil {
		return nil, err
	}
	recordCount, err := sr.u32()
	if err != nil {
		return nil, err
	}
	records, err := parseFlowRecords(sr, recordCount)
	if err != nil {
		return nil, err
	}
	return &ExpandedFlowSample{
		SequenceNum:  seq,
		SourceID:     DataSource{Type: sourceType, Index: sourceIndex},
		SamplingRate: rate,
		SamplePool:   pool,
		Drops:        drops,
		InputIf:      inputIf,
		OutputIf:     outputIf,
		Records:      records,
	}, nil
}

func parseStandardCounterSample(sr *xdrReader) (*CounterSample, error) {
	seq, err := sr.u32()
	if err != nil {
		return nil, err
	}
	packed, err := sr.u32()
	if err != nil {
		return nil, err
	}
	source := DecodeDataSource(packed)
	recordCount, err := sr.u32()
	if err != nil {
		return nil, err
	}
	records, err := parseCounterRecords(sr, recordCount)
	if err != nil {
		return nil, err
	}
	return &CounterSample{SequenceNum: seq, SourceID: source, Records: records}, nil
}

func parseExpandedCounterSample(sr *xdrReader) (*ExpandedCounterSample, error) {
	seq, err := sr.u32()
	if err != nil {
		return nil, err
	}
	sourceType, err := sr.u32()
	if err != nil {
		return nil, err
	}
	sourceIndex, err := sr.u32()
	if err != nil {
		return nil, err
	}
	recordCount, err := sr.u32()
	if err != nil {
		return nil, err
	}
	records, err := parseCounterRecords(sr, recordCount)
	if err != nil {
		return nil, err
	}
	return &ExpandedCounterSample{
		SequenceNum: seq,
		SourceID:    DataSource{Type: sourceType, Index: sourceIndex},
		Records:     records,
	}, nil
}

func parseFlowRecords(sr *xdrReader, count uint32) ([]FlowRecord, error) {
	if uint64(count) > uint64(sr.remaining()/4) {
		return nil, truncated()
	}
	records := make([]FlowRecord, 0, count)
	for i := uint32(0); i < count; i++ {
		header, err := sr.u32()
		if err != nil {
			return nil, err
		}
		enterprise, format := UnpackEnterpriseFormat(header)
		body, err := alignedBody(sr)
		if err != nil {
			return nil, err
		}
		if enterprise != 0 {
			records = append(records, &RawRecord{Enterprise: enterprise, Format: format, Data: body})
			continue
		}
		rec, err := decodeFlowRecord(format, body)
		if err != nil {
			return nil, fmt.Errorf("flow record %d: %w", i, err)
		}
		records = append(records, rec)
	}
	return records, nil
}

func parseCounterRecords(sr *xdrReader, count uint32) ([]CounterRecord, error) {
	if uint64(count) > uint64(sr.remaining()/4) {
		return nil, truncated()
	}
	records := make([]CounterRecord, 0, count)
	for i := uint32(0); i < count; i++ {
		header, err := sr.u32()
		if err != nil {
			return nil, err
		}
		enterprise, format := UnpackEnterpriseFormat(header)
		body, err := alignedBody(sr)
		if err != nil {
			return nil, err
		}
		if enterprise != 0 {
			records = append(records, &RawRecord{Enterprise: enterprise, Format: format, Data: body})
			continue
		}
		rec, err := decodeCounterRecord(format, body)
		if err != nil {
			return nil, fmt.Errorf("counter record %d: %w", i, err)
		}
		records = append(records, rec)
	}
	return records, nil
}

func decodeFlowRecord(format uint32, body []byte) (FlowRecord, error) {
	rr := &xdrReader{buf: body}
	switch format {
	case FlowRawPacketHeader:
		rec := &RawPacketHeader{}
		var err error
		if rec.HeaderProtocol, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.FrameLength, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.Stripped, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.HeaderLength, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.HeaderBytes, err = rr.opaque(); err != nil {
			return nil, err
		}
		if int(rec.HeaderLength) != len(rec.HeaderBytes) {
			return nil, malformed("raw header length %d does not match opaque length %d",
				rec.HeaderLength, len(rec.HeaderBytes))
		}
		if rr.remaining() != 0 {
			return nil, malformed("raw packet header has %d trailing bytes", rr.remaining())
		}
		return rec, nil
	case FlowExtendedSwitch:
		rec := &ExtendedSwitchData{}
		var err error
		if rec.SrcVLAN, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.SrcPriority, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.DstVLAN, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.DstPriority, err = rr.u32(); err != nil {
			return nil, err
		}
		if rr.remaining() != 0 {
			return nil, malformed("extended switch data has %d trailing bytes", rr.remaining())
		}
		return rec, nil
	case FlowExtendedRouter:
		rec := &ExtendedRouterData{}
		nextHop, err := rr.address()
		if err != nil {
			return nil, err
		}
		rec.NextHop = nextHop
		if rec.SrcPrefixLen, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.DstPrefixLen, err = rr.u32(); err != nil {
			return nil, err
		}
		if rr.remaining() != 0 {
			return nil, malformed("extended router data has %d trailing bytes", rr.remaining())
		}
		return rec, nil
	default:
		// Unknown standard-format record: preserve and continue.
		return &RawRecord{Enterprise: 0, Format: format, Data: body}, nil
	}
}

func decodeCounterRecord(format uint32, body []byte) (CounterRecord, error) {
	rr := &xdrReader{buf: body}
	switch format {
	case CounterGenericInterface:
		rec := &GenericInterfaceCounters{}
		var err error
		if rec.IfIndex, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.IfType, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.IfSpeed, err = rr.u64(); err != nil {
			return nil, err
		}
		if rec.IfDirection, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.IfStatus, err = rr.u32(); err != nil {
			return nil, err
		}
		if rec.IfInOctets, err = rr.u64(); err != nil {
			return nil, err
		}
		u32Fields := []*uint32{
			&rec.IfInUcastPkts, &rec.IfInMulticastPkts, &rec.IfInBroadcastPkts,
			&rec.IfInDiscards, &rec.IfInErrors, &rec.IfInUnknownProtos,
			&rec.IfOutUcastPkts, &rec.IfOutMulticastPkts, &rec.IfOutBroadcastPkts,
			&rec.IfOutDiscards, &rec.IfOutErrors, &rec.IfPromiscuousMode,
		}
		for _, f := range u32Fields {
			if *f, err = rr.u32(); err != nil {
				return nil, err
			}
		}
		if rr.remaining() != 0 {
			return nil, malformed("generic interface counters have %d trailing bytes", rr.remaining())
		}
		return rec, nil
	case CounterEthernet:
		rec := &EthernetCounters{}
		fields := []*uint32{
			&rec.Dot3StatsAlignmentErrors, &rec.Dot3StatsFCSErrors,
			&rec.Dot3StatsSingleCollisionFrames, &rec.Dot3StatsMultipleCollisionFrames,
			&rec.Dot3StatsSQETestErrors, &rec.Dot3StatsDeferredTransmissions,
			&rec.Dot3StatsLateCollisions, &rec.Dot3StatsExcessiveCollisions,
			&rec.Dot3StatsInternalMacTransmitErrors, &rec.Dot3StatsCarrierSenseErrors,
			&rec.Dot3StatsFrameTooLongs, &rec.Dot3StatsInternalMacReceiveErrors,
			&rec.Dot3HCStatsSymbolErrors,
		}
		for idx := range fields {
			v, err := rr.u32()
			if err != nil {
				return nil, err
			}
			*fields[idx] = v
		}
		if rr.remaining() != 0 {
			return nil, malformed("ethernet counters have %d trailing bytes", rr.remaining())
		}
		return rec, nil
	default:
		return &RawRecord{Enterprise: 0, Format: format, Data: body}, nil
	}
}
