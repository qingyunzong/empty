package srtcodec

import "encoding/binary"

// Encode validates and serializes one SRT packet into a fresh allocation.
func Encode(p *Packet) ([]byte, error) {
	return AppendEncode(nil, p)
}

// AppendEncode serializes p onto dst and returns the extended buffer.
func AppendEncode(dst []byte, p *Packet) ([]byte, error) {
	if p == nil {
		return nil, ErrMalformed
	}
	switch p.Type {
	case PacketData:
		return encodeData(dst, p)
	case PacketHandshake, PacketKeepAlive, PacketACK, PacketNAK, PacketShutdown:
		return encodeControl(dst, p)
	default:
		return nil, ErrUnsupportedType
	}
}

func encodeData(dst []byte, p *Packet) ([]byte, error) {
	if p.SeqNo > 0x7FFFFFFF {
		return nil, ErrMalformed
	}
	if p.Position > PositionSolo {
		return nil, ErrMalformed
	}
	if p.MessageNumber > 0x1FFFFFFF {
		return nil, ErrMalformed
	}
	if p.DataExt != nil {
		if p.Position != PositionFirst && p.Position != PositionSolo {
			return nil, ErrMalformed
		}
		if p.DataExt.Type != DataExtFEC || p.DataExt.Length == 0 {
			return nil, ErrMalformed
		}
		if len(p.DataExt.Data) != int(p.DataExt.Length)*4 {
			return nil, ErrMalformed
		}
	}
	out := dst
	var hdr [HeaderSize]byte
	binary.BigEndian.PutUint32(hdr[0:4], p.SeqNo)
	binary.BigEndian.PutUint32(hdr[4:8], dataMessageField(p))
	// Timestamp word (hdr[8:12]) is not modeled and stays zero.
	binary.BigEndian.PutUint32(hdr[12:16], p.Socket)
	out = append(out, hdr[:]...)
	if p.DataExt != nil {
		var ext [dataExtensionHeader]byte
		binary.BigEndian.PutUint16(ext[0:2], p.DataExt.Type)
		binary.BigEndian.PutUint16(ext[2:4], p.DataExt.Length)
		out = append(out, ext[:]...)
		out = append(out, p.DataExt.Data...)
	}
	out = append(out, p.Payload...)
	return out, nil
}

func dataMessageField(p *Packet) uint32 {
	field := uint32(p.Position)<<30 | p.MessageNumber&0x1FFFFFFF
	if p.Order {
		field |= 0x04000000
	}
	return field
}

func encodeControl(dst []byte, p *Packet) ([]byte, error) {
	var cif []byte
	var err error
	switch p.Type {
	case PacketHandshake:
		cif, err = encodeHandshake(p.Handshake)
	case PacketACK:
		cif, err = encodeACK(p.ACK)
	case PacketNAK:
		cif, err = encodeNAK(p.NAK)
	case PacketKeepAlive, PacketShutdown:
		if len(p.Payload) != 0 || p.Handshake != nil || p.ACK != nil || p.NAK != nil {
			err = ErrMalformed
		}
	}
	if err != nil {
		return nil, err
	}
	out := dst
	var hdr [HeaderSize]byte
	binary.BigEndian.PutUint32(hdr[0:4], 0x80000000|controlType(p.Type))
	binary.BigEndian.PutUint32(hdr[4:8], p.SeqNo)
	// Timestamp word stays zero.
	binary.BigEndian.PutUint32(hdr[12:16], p.Socket)
	out = append(out, hdr[:]...)
	out = append(out, cif...)
	return out, nil
}

func controlType(t PacketType) uint32 {
	switch t {
	case PacketHandshake:
		return TypeHandshake
	case PacketKeepAlive:
		return TypeKeepAlive
	case PacketACK:
		return TypeACK
	case PacketNAK:
		return TypeNAK
	case PacketShutdown:
		return TypeShutdown
	default:
		return 0
	}
}

func encodeHandshake(hs *Handshake) ([]byte, error) {
	if hs == nil {
		return nil, ErrMalformed
	}
	extBytes, err := validateTLVs(hs.Extensions)
	if err != nil {
		return nil, err
	}
	out := make([]byte, handshakeBaseCIF, handshakeBaseCIF+extBytes)
	binary.BigEndian.PutUint32(out[0:4], hs.Version)
	binary.BigEndian.PutUint32(out[4:8], hs.ISN)
	binary.BigEndian.PutUint32(out[8:12], hs.MTU)
	binary.BigEndian.PutUint32(out[12:16], hs.FlowWindow)
	binary.BigEndian.PutUint32(out[16:20], hs.HandshakeType)
	binary.BigEndian.PutUint32(out[20:24], hs.SocketID)
	binary.BigEndian.PutUint32(out[24:28], hs.SynCookie)
	binary.BigEndian.PutUint32(out[28:32], hs.PeerIP)
	binary.BigEndian.PutUint16(out[32:34], hs.PeerPort)
	binary.BigEndian.PutUint16(out[34:36], hs.Reserved)
	for _, tlv := range hs.Extensions {
		var head [4]byte
		binary.BigEndian.PutUint16(head[0:2], tlv.Type)
		binary.BigEndian.PutUint16(head[2:4], tlv.Length)
		out = append(out, head[:]...)
		out = append(out, tlv.Value...)
	}
	return out, nil
}

func validateTLVs(tlvs []HandshakeTLV) (int, error) {
	total := 0
	for _, tlv := range tlvs {
		if tlv.Type == 0 || tlv.Length == 0 || tlv.Length%4 != 0 {
			return 0, ErrMalformed
		}
		if len(tlv.Value) != int(tlv.Length) {
			return 0, ErrMalformed
		}
		total += 4 + int(tlv.Length)
	}
	return total, nil
}

func encodeACK(info *ACKInfo) ([]byte, error) {
	if info == nil {
		return nil, ErrMalformed
	}
	out := make([]byte, ackCIFSize)
	binary.BigEndian.PutUint32(out[0:4], info.LastACKedSeq)
	binary.BigEndian.PutUint32(out[4:8], info.RTT)
	binary.BigEndian.PutUint32(out[8:12], info.RTTVariance)
	binary.BigEndian.PutUint32(out[12:16], info.BufAvail)
	binary.BigEndian.PutUint32(out[16:20], info.RecvRate)
	binary.BigEndian.PutUint32(out[20:24], info.EstLinkCap)
	return out, nil
}

func encodeNAK(ranges []NAKRange) ([]byte, error) {
	if len(ranges) == 0 {
		return nil, ErrMalformed
	}
	out := make([]byte, 0, len(ranges)*8)
	var lastEnd uint32
	for idx, entry := range ranges {
		if entry.First > entry.Last {
			return nil, ErrMalformed
		}
		if idx != 0 && entry.First <= lastEnd {
			return nil, ErrMalformed
		}
		lastEnd = entry.Last
		if entry.First == entry.Last {
			out = binary.BigEndian.AppendUint32(out, entry.First)
			continue
		}
		if entry.First&0x80000000 != 0 || entry.Last&0x80000000 != 0 {
			// The range marker shares the high bit; sequence numbers above
			// 0x7FFFFFFE cannot be represented as ranges.
			return nil, ErrMalformed
		}
		out = binary.BigEndian.AppendUint32(out, entry.First|0x80000000)
		out = binary.BigEndian.AppendUint32(out, entry.Last)
	}
	return out, nil
}
