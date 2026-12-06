package sflow

import (
	"fmt"
)

// MarshalDatagram encodes a Datagram as an sFlow v5 XDR payload.
func MarshalDatagram(dg *Datagram) ([]byte, error) {
	if dg == nil {
		return nil, malformed("nil datagram")
	}
	if dg.Version != 0 && dg.Version != Version5 {
		return nil, malformed("unsupported sFlow version %d", dg.Version)
	}
	if dg.AgentAddress == nil {
		return nil, malformed("missing agent address")
	}
	w := &xdrWriter{}
	w.u32(Version5)
	if err := w.address(dg.AgentAddress); err != nil {
		return nil, err
	}
	w.u32(dg.SubAgentID)
	w.u32(dg.SequenceNum)
	w.u32(dg.UptimeMS)
	w.u32(uint32(len(dg.Samples)))
	for i, sample := range dg.Samples {
		if err := marshalSample(w, sample); err != nil {
			return nil, fmt.Errorf("sample %d: %w", i, err)
		}
	}
	return w.buf, nil
}

func marshalSample(w *xdrWriter, sample Sample) error {
	switch s := sample.(type) {
	case *FlowSample:
		body, err := marshalStandardFlowBody(s)
		if err != nil {
			return err
		}
		w.u32(PackEnterpriseFormat(0, SampleFlow))
		w.u32(uint32(len(body)))
		w.raw(body)
	case *ExpandedFlowSample:
		body, err := marshalExpandedFlowBody(s)
		if err != nil {
			return err
		}
		w.u32(PackEnterpriseFormat(0, SampleExpandedFlow))
		w.u32(uint32(len(body)))
		w.raw(body)
	case *CounterSample:
		body := marshalStandardCounterBody(s)
		w.u32(PackEnterpriseFormat(0, SampleCounter))
		w.u32(uint32(len(body)))
		w.raw(body)
	case *ExpandedCounterSample:
		body := marshalExpandedCounterBody(s)
		w.u32(PackEnterpriseFormat(0, SampleExpandedCount))
		w.u32(uint32(len(body)))
		w.raw(body)
	case *RawSample:
		if len(s.Data)%4 != 0 {
			return malformed("raw sample body is not 4-byte aligned")
		}
		w.u32(s.Format)
		w.u32(uint32(len(s.Data)))
		w.raw(s.Data)
	default:
		return malformed("unknown sample type %T", sample)
	}
	return nil
}

func marshalStandardFlowBody(s *FlowSample) ([]byte, error) {
	w := &xdrWriter{}
	w.u32(s.SequenceNum)
	w.u32(s.SourceID.Encode())
	w.u32(s.SamplingRate)
	w.u32(s.SamplePool)
	w.u32(s.Drops)
	w.u32(s.InputIf)
	w.u32(s.OutputIf)
	if err := writeFlowRecords(w, s.Records); err != nil {
		return nil, err
	}
	return w.buf, nil
}

func marshalExpandedFlowBody(s *ExpandedFlowSample) ([]byte, error) {
	w := &xdrWriter{}
	w.u32(s.SequenceNum)
	w.u32(s.SourceID.Type)
	w.u32(s.SourceID.Index)
	w.u32(s.SamplingRate)
	w.u32(s.SamplePool)
	w.u32(s.Drops)
	w.u32(s.InputIf)
	w.u32(s.OutputIf)
	if err := writeFlowRecords(w, s.Records); err != nil {
		return nil, err
	}
	return w.buf, nil
}

func marshalStandardCounterBody(s *CounterSample) []byte {
	w := &xdrWriter{}
	w.u32(s.SequenceNum)
	w.u32(s.SourceID.Encode())
	writeCounterRecords(w, s.Records)
	return w.buf
}

func marshalExpandedCounterBody(s *ExpandedCounterSample) []byte {
	w := &xdrWriter{}
	w.u32(s.SequenceNum)
	w.u32(s.SourceID.Type)
	w.u32(s.SourceID.Index)
	writeCounterRecords(w, s.Records)
	return w.buf
}

func writeFlowRecords(w *xdrWriter, records []FlowRecord) error {
	w.u32(uint32(len(records)))
	for i, record := range records {
		body, err := marshalFlowRecord(record)
		if err != nil {
			return fmt.Errorf("flow record %d: %w", i, err)
		}
		if len(body)%4 != 0 {
			return malformed("flow record body is not 4-byte aligned")
		}
		w.u32(PackEnterpriseFormat(record.FlowEnterprise(), record.FlowFormat()))
		w.u32(uint32(len(body)))
		w.raw(body)
	}
	return nil
}

func writeCounterRecords(w *xdrWriter, records []CounterRecord) {
	w.u32(uint32(len(records)))
	for _, record := range records {
		body := marshalCounterRecord(record)
		w.u32(PackEnterpriseFormat(record.CounterEnterprise(), record.CounterFormat()))
		w.u32(uint32(len(body)))
		w.raw(body)
	}
}

func marshalFlowRecord(record FlowRecord) ([]byte, error) {
	w := &xdrWriter{}
	switch rec := record.(type) {
	case *RawPacketHeader:
		if rec.HeaderLength == 0 {
			rec.HeaderLength = uint32(len(rec.HeaderBytes))
		}
		if int(rec.HeaderLength) != len(rec.HeaderBytes) {
			return nil, malformed("raw header length %d does not match %d payload bytes",
				rec.HeaderLength, len(rec.HeaderBytes))
		}
		w.u32(rec.HeaderProtocol)
		w.u32(rec.FrameLength)
		w.u32(rec.Stripped)
		w.u32(rec.HeaderLength)
		w.opaque(rec.HeaderBytes)
	case *ExtendedSwitchData:
		w.u32(rec.SrcVLAN)
		w.u32(rec.SrcPriority)
		w.u32(rec.DstVLAN)
		w.u32(rec.DstPriority)
	case *ExtendedRouterData:
		if rec.NextHop == nil {
			return nil, malformed("extended router record requires a next hop address")
		}
		if err := w.address(rec.NextHop); err != nil {
			return nil, err
		}
		w.u32(rec.SrcPrefixLen)
		w.u32(rec.DstPrefixLen)
	case *RawRecord:
		if len(rec.Data)%4 != 0 {
			return nil, malformed("raw flow record body is not 4-byte aligned")
		}
		w.raw(rec.Data)
	default:
		return nil, malformed("unknown flow record type %T", record)
	}
	return w.buf, nil
}

func marshalCounterRecord(record CounterRecord) []byte {
	w := &xdrWriter{}
	switch rec := record.(type) {
	case *GenericInterfaceCounters:
		w.u32(rec.IfIndex)
		w.u32(rec.IfType)
		w.u64(rec.IfSpeed)
		w.u32(rec.IfDirection)
		w.u32(rec.IfStatus)
		w.u64(rec.IfInOctets)
		w.u32(rec.IfInUcastPkts)
		w.u32(rec.IfInMulticastPkts)
		w.u32(rec.IfInBroadcastPkts)
		w.u32(rec.IfInDiscards)
		w.u32(rec.IfInErrors)
		w.u32(rec.IfInUnknownProtos)
		w.u32(rec.IfOutUcastPkts)
		w.u32(rec.IfOutMulticastPkts)
		w.u32(rec.IfOutBroadcastPkts)
		w.u32(rec.IfOutDiscards)
		w.u32(rec.IfOutErrors)
		w.u32(rec.IfPromiscuousMode)
	case *EthernetCounters:
		w.u32(rec.Dot3StatsAlignmentErrors)
		w.u32(rec.Dot3StatsFCSErrors)
		w.u32(rec.Dot3StatsSingleCollisionFrames)
		w.u32(rec.Dot3StatsMultipleCollisionFrames)
		w.u32(rec.Dot3StatsSQETestErrors)
		w.u32(rec.Dot3StatsDeferredTransmissions)
		w.u32(rec.Dot3StatsLateCollisions)
		w.u32(rec.Dot3StatsExcessiveCollisions)
		w.u32(rec.Dot3StatsInternalMacTransmitErrors)
		w.u32(rec.Dot3StatsCarrierSenseErrors)
		w.u32(rec.Dot3StatsFrameTooLongs)
		w.u32(rec.Dot3StatsInternalMacReceiveErrors)
		w.u32(rec.Dot3HCStatsSymbolErrors)
	case *RawRecord:
		w.raw(rec.Data)
	}
	return w.buf
}
