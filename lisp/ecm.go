package lisp

import (
	"net"
)

const (
	protoUDP  = 17
	udpHeader = 8
)

// parseECM unwraps a type-8 frame: an IPv4 or IPv6 header followed by a UDP
// header and an inner LISP control message. All lengths are validated against
// the bytes actually present before descending into the inner message.
func parseECM(c *cursor, depth, maxDepth int, baseOffset int64) (*EncapsulatedControl, *FrameError) {
	// Outer 4-byte LISP header: type 8 in the high nibble, remaining bits
	// reserved and required to be zero.
	header := c.u32()
	if c.err != nil {
		return nil, c.err
	}
	if header&0x0fffffff != 0 {
		return nil, frameError(KindBadHeader, "non-zero reserved bits in the encapsulation LISP header")
	}
	if c.remaining() < 1 {
		return nil, frameError(KindTruncated, "encapsulation header is not followed by an IP packet")
	}
	version := c.b[c.pos] >> 4
	var (
		src, dst net.IP
		frameEnd int
	)
	switch version {
	case 4:
		var err *FrameError
		var l4Start int
		src, dst, l4Start, frameEnd, err = parseIPv4(c)
		if err == nil {
			c.pos = l4Start
		}
		if err != nil {
			return nil, err
		}
	case 6:
		var err *FrameError
		var l4Start int
		src, dst, l4Start, frameEnd, err = parseIPv6(c)
		if err == nil {
			c.pos = l4Start
		}
		if err != nil {
			return nil, err
		}
	default:
		return nil, frameErrorf(KindBadHeader, "outer IP version %d is neither 4 nor 6", version)
	}

	udpEnd, srcPort, dstPort, err := parseUDP(c, c.pos, frameEnd)
	if err != nil {
		return nil, err
	}

	// The inner LISP message fills the UDP payload and ends exactly at the IP
	// total length; trailing bytes are rejected so length fields cannot be used
	// to smuggle additional frames.
	// The three-index slice bounds the cursor's capacity to the inner window
	// so the outer frame's trailing storage cannot be read as inner bytes.
	innerBuf := c.b[udpEnd:frameEnd:frameEnd]
	if len(innerBuf) == 0 {
		return nil, frameError(KindTruncated, "encapsulated frame carries no inner LISP message")
	}
	inner, consumed, derr := decodeAt(innerBuf, baseOffset+int64(udpEnd), depth, maxDepth)
	if derr != nil {
		if fe, ok := derr.(*FrameError); ok {
			return nil, fe
		}
		return nil, frameError(KindBadHeader, derr.Error())
	}
	if consumed != len(innerBuf) {
		return nil, frameError(KindTrailingBytes, "inner LISP message does not fill the UDP payload")
	}
	c.pos = frameEnd
	return &EncapsulatedControl{
		SrcIP:   src,
		DstIP:   dst,
		SrcPort: srcPort,
		DstPort: dstPort,
		Inner:   inner,
	}, nil
}

func parseIPv4(c *cursor) (net.IP, net.IP, int, int, *FrameError) {
	start := c.pos
	if !c.need(20) {
		return nil, nil, 0, 0, c.err
	}
	ihl := int(c.b[start]&0x0f) * 4
	if ihl < 20 {
		return nil, nil, 0, 0, frameError(KindBadHeader, "IPv4 IHL is smaller than 20 bytes")
	}
	totalLen := int(u16(c.b[start+2:]))
	proto := c.b[start+9]
	if proto != protoUDP {
		return nil, nil, 0, 0, frameErrorf(KindBadHeader, "outer IPv4 protocol %d is not UDP", proto)
	}
	if totalLen < ihl+udpHeader {
		return nil, nil, 0, 0, frameError(KindBadHeader, "IPv4 total length does not cover a UDP header and its payload")
	}
	ipEnd, ok := addCap(start, totalLen)
	if !ok || ipEnd > c.limit {
		// The encapsulated frame is likely still arriving; surface a
		// truncation so the streaming decoder keeps buffering.
		return nil, nil, 0, 0, frameError(KindTruncated, "IPv4 total length extends beyond the buffered bytes")
	}
	if !c.need(ihl) {
		return nil, nil, 0, 0, c.err
	}
	c.pos = start + ihl
	src := net.IP(append(net.IP(nil), c.b[start+12:start+16]...))
	dst := net.IP(append(net.IP(nil), c.b[start+16:start+20]...))
	l4Start := start + ihl
	return src, dst, l4Start, ipEnd, nil
}

func parseIPv6(c *cursor) (net.IP, net.IP, int, int, *FrameError) {
	start := c.pos
	if !c.need(40) {
		return nil, nil, 0, 0, c.err
	}
	if c.b[start]>>4 != 6 {
		return nil, nil, 0, 0, frameError(KindBadHeader, "expected IPv6 outer header")
	}
	payloadLen := int(u16(c.b[start+4:]))
	nextHeader := c.b[start+6]
	if nextHeader != protoUDP {
		return nil, nil, 0, 0, frameErrorf(KindBadHeader, "outer IPv6 next-header %d is not UDP", nextHeader)
	}
	end, ok := addCap(start+40, payloadLen)
	if !ok {
		return nil, nil, 0, 0, frameError(KindBadHeader, "IPv6 payload length overflows")
	}
	if payloadLen < udpHeader {
		return nil, nil, 0, 0, frameError(KindBadHeader, "IPv6 payload length does not cover a UDP header and its payload")
	}
	if end > c.limit {
		return nil, nil, 0, 0, frameError(KindTruncated, "IPv6 payload length extends beyond the buffered bytes")
	}
	c.pos = start + 40
	src := net.IP(append(net.IP(nil), c.b[start+8:start+24]...))
	dst := net.IP(append(net.IP(nil), c.b[start+24:start+40]...))
	return src, dst, start + 40, end, nil
}

func parseUDP(c *cursor, l4Start, frameEnd int) (int, uint16, uint16, *FrameError) {
	if frameEnd-l4Start < udpHeader {
		return 0, 0, 0, frameError(KindBadHeader, "no room for the outer UDP header")
	}
	srcPort := u16(c.b[l4Start:])
	dstPort := u16(c.b[l4Start+2:])
	udpLen := int(u16(c.b[l4Start+4:]))
	if udpLen < udpHeader || l4Start+udpLen > frameEnd {
		return 0, 0, 0, frameError(KindBadHeader, "UDP length is inconsistent with the outer IP length")
	}
	return l4Start + udpHeader, srcPort, dstPort, nil
}

func u16(b []byte) uint16 {
	return uint16(b[0])<<8 | uint16(b[1])
}

// writeECM rebuilds an IPv4/IPv6 + UDP encapsulation around an encoded inner
// control message. The outer IP family is derived from SrcIP/DstIP.
func writeECM(w *writer, e *EncapsulatedControl, depth, maxDepth int) error {
	if maxDepth == 0 {
		maxDepth = DefaultMaxEncapsulationDepth
	}
	if depth+1 > maxDepth {
		return frameError(KindNestingLimit, "encapsulation depth exceeds the configured limit")
	}
	if e.Inner == nil {
		return frameError(KindBadHeader, "encapsulated message has no inner control message")
	}
	inner, err := marshalAt(e.Inner, depth+1, maxDepth)
	if err != nil {
		return err
	}
	// Outer LISP encapsulation header (RFC 9301 §6.1.8): type 8, reserved 0.
	w.u32(uint32(TypeEncapsulatedControl) << 28)
	src4 := e.SrcIP.To4()
	dst4 := e.DstIP.To4()
	switch {
	case src4 != nil && dst4 != nil:
		writeIPv4UDP(w, src4, dst4, e.SrcPort, e.DstPort, inner)
	case src4 == nil && dst4 == nil && len(e.SrcIP) == net.IPv6len && len(e.DstIP) == net.IPv6len:
		writeIPv6UDP(w, e.SrcIP, e.DstIP, e.SrcPort, e.DstPort, inner)
	default:
		return frameError(KindBadAFI, "outer source and destination IP families must match")
	}
	return nil
}

func writeIPv4UDP(w *writer, src, dst net.IP, srcPort, dstPort uint16, payload []byte) {
	ihl := 20
	totalLen := ihl + udpHeader + len(payload)
	header := make([]byte, ihl)
	header[0] = 0x45
	header[1] = 0
	header[2] = byte(totalLen >> 8)
	header[3] = byte(totalLen)
	header[8] = 64 // TTL
	header[9] = protoUDP
	copy(header[12:16], src)
	copy(header[16:20], dst)
	w.raw(header)
	writeUDP(w, src, dst, 4, srcPort, dstPort, payload)
}

func writeIPv6UDP(w *writer, src, dst net.IP, srcPort, dstPort uint16, payload []byte) {
	header := make([]byte, 40)
	header[0] = 6 << 4
	payloadLen := udpHeader + len(payload)
	header[4] = byte(payloadLen >> 8)
	header[5] = byte(payloadLen)
	header[6] = protoUDP
	header[7] = 64
	copy(header[8:24], src)
	copy(header[24:40], dst)
	w.raw(header)
	writeUDP(w, src, dst, 6, srcPort, dstPort, payload)
}

func writeUDP(w *writer, src, dst net.IP, ipVersion byte, srcPort, dstPort uint16, payload []byte) {
	udpLen := udpHeader + len(payload)
	udp := make([]byte, udpHeader)
	udp[0] = byte(srcPort >> 8)
	udp[1] = byte(srcPort)
	udp[2] = byte(dstPort >> 8)
	udp[3] = byte(dstPort)
	udp[4] = byte(udpLen >> 8)
	udp[5] = byte(udpLen)
	udp[6], udp[7] = 0, 0
	sum := udpChecksum(src, dst, ipVersion, udp, payload)
	if sum == 0 && ipVersion == 6 {
		sum = 0xffff
	}
	udp[6] = byte(sum >> 8)
	udp[7] = byte(sum)
	w.raw(udp)
	w.raw(payload)
}

// udpChecksum computes the RFC 768 / RFC 2460 pseudo-header checksum.
func udpChecksum(src, dst net.IP, ipVersion byte, udpHeader, payload []byte) uint16 {
	sum := uint32(0)
	if ipVersion == 4 {
		udpLen := len(udpHeader) + len(payload)
		pseudo := make([]byte, 0, 12)
		pseudo = append(pseudo, src.To4()...)
		pseudo = append(pseudo, dst.To4()...)
		pseudo = append(pseudo, 0, protoUDP, byte(udpLen>>8), byte(udpLen))
		sum = checksumWords(pseudo, 0)
	} else {
		pseudo := make([]byte, 40)
		copy(pseudo[0:16], src)
		copy(pseudo[16:32], dst)
		udpLen := len(udpHeader) + len(payload)
		pseudo[35] = protoUDP
		pseudo[36] = byte(udpLen >> 24)
		pseudo[37] = byte(udpLen >> 16)
		pseudo[38] = byte(udpLen >> 8)
		pseudo[39] = byte(udpLen)
		sum = checksumWords(pseudo, 0)
	}
	sum = checksumWords(udpHeader, sum)
	sum = checksumWords(payload, sum)
	for sum>>16 != 0 {
		sum = (sum & 0xffff) + (sum >> 16)
	}
	return ^uint16(sum)
}

func checksumWords(b []byte, acc uint32) uint32 {
	for i := 0; i+1 < len(b); i += 2 {
		acc += uint32(b[i])<<8 | uint32(b[i+1])
	}
	if len(b)%2 == 1 {
		acc += uint32(b[len(b)-1]) << 8
	}
	return acc
}
