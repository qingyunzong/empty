package lisp

import (
	"net"
)

// Hard caps that keep per-frame loop counts bounded even when the stream
// ceiling allows large frames. They are deliberately generous for control
// traffic but make adversarial count fields fail fast.
const (
	maxRecordCount   = 4096
	maxLocatorCount  = 1024
	maxITRCount      = 32
	maxEIDCount      = 1024
	maxAuthDataBytes = 1 << 20
)

// DecodeFrame parses one complete, self-contained LISP control frame. It never
// panics: every malformed input yields a non-nil error instead.
func DecodeFrame(frame []byte) (Message, error) {
	msg, _, err := decodeFrame(frame, 0, 0, DefaultMaxEncapsulationDepth, true)
	return msg, err
}

func decodeFrame(b []byte, offset int64, depth, maxDepth int, exact bool) (Message, int, error) {
	msg, n, err := decodeAt(b, offset, depth, maxDepth)
	if err == nil && exact && n != len(b) {
		return nil, 0, withOffset(frameError(KindTrailingBytes, "frame contains bytes beyond the declared structure"), offset)
	}
	return msg, n, err
}

// decodeAt parses one message at the start of b, returning the message, the
// number of bytes consumed and any validation error. depth counts nested
// Encapsulated Control Message headers already unwrapped.
func decodeAt(b []byte, offset int64, depth, maxDepth int) (Message, int, error) {
	if len(b) < 4 {
		return nil, 0, withOffset(frameError(KindTruncated, "frame shorter than the 4-byte LISP header"), offset)
	}
	msgType := MessageType(b[0] >> 4)
	c := newReadCursor(b)

	var (
		msg Message
		err *FrameError
	)
	switch msgType {
	case TypeMapRequest:
		msg, err = parseMapRequest(c)
	case TypeMapReply:
		msg, err = parseMapReply(c)
	case TypeMapRegister:
		msg, err = parseMapRegister(c, false)
	case TypeMapNotify:
		msg, err = parseMapRegister(c, true)
	case TypeEncapsulatedControl:
		if depth+1 > maxDepth {
			return nil, 0, withOffset(frameError(KindNestingLimit, "encapsulation depth exceeds the configured limit"), offset)
		}
		msg, err = parseECM(c, depth+1, maxDepth, offset)
	default:
		return nil, 0, withOffset(frameErrorf(KindUnknownMessageType, "message type %d is not defined", msgType), offset)
	}
	if err != nil {
		return nil, 0, withOffset(err, offset)
	}
	if c.err != nil {
		return nil, 0, withOffset(c.err, offset)
	}
	return msg, c.pos, nil
}

func withOffset(e *FrameError, offset int64) error {
	e.Offset = offset
	return e
}

func parseMapRequest(c *cursor) (*MapRequest, *FrameError) {
	req := &MapRequest{}
	first := c.u8()
	second := c.u8()
	irc := int(second >> 3)
	lastRLOC := second&0x04 != 0
	c.skip(2) // reserved

	req.Authoritative = first&0x08 != 0
	req.MapDataPresent = first&0x04 != 0
	req.Probe = first&0x02 != 0
	req.SMR = first&0x01 != 0
	req.SMRInvoked = second&0x02 != 0
	req.Pitr = second&0x01 != 0
	req.Referral = lastRLOC

	req.Nonce = c.u64()

	// Source-EID-AFI + optional Source-EID.
	req.SourceEIDAFI = c.readAFI()
	if c.err != nil {
		return nil, c.err
	}
	if err := validateAFI(req.SourceEIDAFI); err != nil {
		return nil, err
	}
	req.SourceEID = c.readAddr(req.SourceEIDAFI)

	// At least one ITR-RLOC pair MUST be present.
	if irc == 0 || irc > maxITRCount {
		return nil, frameErrorf(KindBadCount, "ITR-RLOC count %d is out of range", irc)
	}
	req.ITRRLOCAFI = c.readAFI()
	if c.err != nil {
		return nil, c.err
	}
	width, ok := req.ITRRLOCAFI.addrWidth()
	if !ok {
		return nil, frameError(KindBadAFI, "ITR-RLOC AFI must be IPv4 or IPv6")
	}
	needBytes, ok := safeMul(irc, width)
	if !ok || c.remaining() < needBytes {
		return nil, frameError(KindTruncated, "declared ITR-RLOC count exceeds remaining frame bytes")
	}
	req.ITRRLOCs = make([]net.IP, 0, irc)
	for i := 0; i < irc; i++ {
		req.ITRRLOCs = append(req.ITRRLOCs, c.readAddr(req.ITRRLOCAFI))
	}

	// EID entries: one AFI prefix applies to all entries; IRC+1 entries exist.
	req.EIDAFI = c.readAFI()
	if c.err != nil {
		return nil, c.err
	}
	eidWidth, ok := req.EIDAFI.addrWidth()
	if !ok {
		return nil, frameError(KindBadAFI, "requested EID AFI must be IPv4 or IPv6")
	}
	entryCount := irc + 1
	if entryCount > maxEIDCount {
		return nil, frameErrorf(KindBadCount, "EID entry count %d exceeds the safety limit", entryCount)
	}
	needEID, ok := safeMul(entryCount, eidWidth)
	if !ok || c.remaining() < needEID {
		return nil, frameError(KindTruncated, "declared EID entries exceed remaining frame bytes")
	}
	req.EIDs = make([]net.IP, 0, entryCount)
	for i := 0; i < entryCount; i++ {
		req.EIDs = append(req.EIDs, c.readAddr(req.EIDAFI))
	}

	if req.MapDataPresent {
		// An embedded Map-Reply reuses the same wire format (4-byte header +
		// nonce + records); parse it in place from the remaining bytes.
		reply, err := parseEmbeddedMapReply(c)
		if err != nil {
			return nil, err
		}
		req.MapReply = reply
	}
	return req, c.err
}

func parseMapReply(c *cursor) (*MapReply, *FrameError) {
	first := c.u8()
	c.skip(2) // reserved
	recordCount := int(c.u8())
	reply := &MapReply{
		Probe:    first&0x02 != 0,
		Enra:     first&0x01 != 0,
		Security: first&0x04 != 0,
		Nonce:    c.u64(),
	}
	if recordCount > maxRecordCount {
		return nil, frameErrorf(KindBadCount, "record count %d exceeds the safety limit", recordCount)
	}
	var err *FrameError
	if reply.Records, err = parseRecords(c, recordCount); err != nil {
		return nil, err
	}
	return reply, c.err
}

// parseEmbeddedMapReply parses a Map-Reply carried inside a Map-Request's
// Map-Data field.
func parseEmbeddedMapReply(c *cursor) (*MapReply, *FrameError) {
	start := c.pos
	if c.remaining() < 12 {
		return nil, frameError(KindTruncated, "Map-Data present but no complete embedded Map-Reply")
	}
	sub := newReadCursor(c.b[start:c.limit:c.limit])
	reply, err := parseMapReply(sub)
	if err != nil {
		return nil, err
	}
	if sub.err != nil {
		return nil, sub.err
	}
	if sub.remaining() != 0 {
		return nil, frameError(KindTrailingBytes, "embedded Map-Reply does not end with its frame")
	}
	c.pos += sub.pos
	return reply, nil
}

// parseRegisterShared implements both Map-Register and Map-Notify, whose
// bodies differ only in the meaning and placement of the xTR-ID flag.
func parseMapRegister(c *cursor, isNotify bool) (Message, *FrameError) {
	c.u8() // type nibble already validated by the dispatcher
	second := c.u8()
	c.skip(1) // reserved
	recordCount := int(c.u8())

	// In a Map-Register the xTR-ID and site-ID are always present per RFC
	// 9301; only Map-Notify uses the R bit to mark them as optional.
	xTRPresent := true
	if isNotify {
		xTRPresent = second&0x80 != 0
	}
	wantNotify := second&0x02 != 0
	proxyReply := second&0x01 != 0

	nonce := c.u64()
	keyID := c.u16()
	authLen := int(c.u16())
	if authLen > maxAuthDataBytes {
		return nil, frameErrorf(KindBadCount, "authentication data length %d exceeds the safety limit", authLen)
	}
	authData := c.take(authLen)
	if c.err != nil {
		return nil, c.err
	}

	var xtr uint128
	var siteID uint64
	if xTRPresent {
		xtr = uint128{Hi: c.u64(), Lo: c.u64()}
		siteID = c.u64()
	}

	if recordCount > maxRecordCount {
		return nil, frameErrorf(KindBadCount, "record count %d exceeds the safety limit", recordCount)
	}
	records, err := parseRecords(c, recordCount)
	if err != nil {
		return nil, err
	}

	if isNotify {
		return &MapNotify{
			XTRPresent: xTRPresent,
			Nonce:      nonce,
			KeyID:      keyID,
			AuthData:   authData,
			XTRID:      xtr,
			SiteID:     siteID,
			Records:    records,
		}, c.err
	}
	return &MapRegister{
		ProxyMapReply: proxyReply,
		WantNotify:    wantNotify,
		Nonce:         nonce,
		KeyID:         keyID,
		AuthData:      authData,
		XTRID:         xtr,
		SiteID:        siteID,
		Records:       records,
	}, c.err
}

func parseRecords(c *cursor, count int) ([]MapRecord, *FrameError) {
	var records []MapRecord
	for i := 0; i < count; i++ {
		rec, err := parseRecord(c)
		if err != nil {
			return nil, err
		}
		records = append(records, rec)
	}
	return records, c.err
}

func parseRecord(c *cursor) (MapRecord, *FrameError) {
	rec := MapRecord{}
	rec.TTL = c.u32()
	if c.err != nil {
		return rec, c.err
	}
	rec.LocatorCount = c.u8()
	rec.MaskLen = c.u8()
	flags := c.u8()
	rec.Action = flags >> 5
	rec.Authoritative = flags&0x10 != 0
	versionByte := c.u8()
	rec.VersionPresent = versionByte&0x80 != 0
	rec.MapVersion = uint16(versionByte&0x7f)<<8 | uint16(c.u8())
	rec.EIDAFI = c.readAFI()
	if c.err != nil {
		return rec, c.err
	}
	if err := validateAFI(rec.EIDAFI); err != nil {
		return rec, err
	}
	switch rec.EIDAFI {
	case AFINone:
		if rec.MaskLen != 0 {
			return rec, frameError(KindBadMask, "mask length must be zero when EID-AFI is none")
		}
	default:
		if err := checkMask(rec.EIDAFI, rec.MaskLen); err != nil {
			return rec, err
		}
	}
	if int(rec.LocatorCount) > maxLocatorCount {
		return rec, frameErrorf(KindBadCount, "locator count %d exceeds the safety limit", rec.LocatorCount)
	}
	rec.EID = c.readAddr(rec.EIDAFI)
	if c.err != nil {
		return rec, c.err
	}

	// Prove the declared locator set fits before allocating/parsing it.
	if rec.LocatorCount == 0 {
		rec.Locators = nil
	} else {
		locators := make([]Locator, 0, rec.LocatorCount)
		for i := 0; i < int(rec.LocatorCount); i++ {
			loc, err := parseLocator(c)
			if err != nil {
				return rec, err
			}
			locators = append(locators, loc)
		}
		rec.Locators = locators
	}
	return rec, c.err
}

func parseLocator(c *cursor) (Locator, *FrameError) {
	loc := Locator{}
	if !c.need(8) {
		return loc, c.err
	}
	flags := c.u8()
	loc.Priority = c.u8()
	loc.Weight = c.u8()
	loc.MulticastPrio = c.u8()
	loc.MulticastWeight = c.u8()
	loc.R = flags&0x80 != 0
	loc.Probe = flags&0x40 != 0
	loc.Nonce = c.u32()
	loc.AFI = c.readAFI()
	if c.err != nil {
		return loc, c.err
	}
	if _, ok := loc.AFI.addrWidth(); !ok {
		return loc, frameError(KindBadAFI, "locator AFI must be IPv4 or IPv6")
	}
	loc.Addr = c.readAddr(loc.AFI)
	return loc, c.err
}

func validateAFI(afi AFI) *FrameError {
	if afi == AFINone || afi == AFIIPv4 || afi == AFIIPv6 {
		return nil
	}
	return frameErrorf(KindBadAFI, "AFI value %d is not supported", afi)
}
