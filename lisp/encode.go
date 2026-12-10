package lisp

import (
	"encoding/binary"
	"net"
)

// Marshal serializes a LISP control message back to its RFC 9301 wire form.
// Structured values are validated before encoding, so a marshaled frame is
// always accepted by DecodeFrame.
func Marshal(m Message) ([]byte, error) {
	return marshalAt(m, 0, DefaultMaxEncapsulationDepth)
}

func marshalAt(m Message, depth, maxDepth int) ([]byte, error) {
	if m == nil {
		return nil, frameError(KindBadHeader, "nil message cannot be marshaled")
	}
	w := newWriter()
	var err error
	switch v := m.(type) {
	case *MapRequest:
		err = writeMapRequest(w, v)
	case *MapReply:
		err = writeMapReply(w, v)
	case *MapRegister:
		err = writeRegister(w, v, false)
	case *MapNotify:
		err = writeRegister(w, v, true)
	case *EncapsulatedControl:
		err = writeECM(w, v, depth, maxDepth)
	default:
		err = frameErrorf(KindUnknownMessageType, "cannot marshal type %T", m)
	}
	if err != nil {
		return nil, err
	}
	return w.b, nil
}

// writer is a simple big-endian byte builder.
type writer struct {
	b []byte
}

func newWriter() *writer { return &writer{b: make([]byte, 0, 64)} }

func (w *writer) u8(v uint8) { w.b = append(w.b, v) }
func (w *writer) u16(v uint16) {
	var buf [2]byte
	binary.BigEndian.PutUint16(buf[:], v)
	w.b = append(w.b, buf[:]...)
}
func (w *writer) u32(v uint32) {
	var buf [4]byte
	binary.BigEndian.PutUint32(buf[:], v)
	w.b = append(w.b, buf[:]...)
}
func (w *writer) u64(v uint64) {
	var buf [8]byte
	binary.BigEndian.PutUint64(buf[:], v)
	w.b = append(w.b, buf[:]...)
}
func (w *writer) raw(v []byte) { w.b = append(w.b, v...) }

func (w *writer) writeAddr(afi AFI, addr []byte) error {
	if afi == AFINone {
		w.u16(0)
		return nil
	}
	width, ok := afi.addrWidth()
	if !ok {
		return frameErrorf(KindBadAFI, "cannot marshal address for AFI %d", afi)
	}
	normalized := normalizeAddr(afi, addr)
	if normalized == nil {
		return frameErrorf(KindBadAFI, "address length %d does not match AFI %d width %d", len(addr), afi, width)
	}
	w.u16(uint16(afi))
	w.raw(normalized)
	return nil
}

// normalizeAddr forces addresses into the fixed width used on the wire for
// the family, accepting Go's 16-byte IPv4-in-IPv6 representation.
func normalizeAddr(afi AFI, addr []byte) []byte {
	ip := net.IP(addr)
	switch afi {
	case AFIIPv4:
		v4 := ip.To4()
		if v4 == nil || len(v4) != net.IPv4len {
			return nil
		}
		return v4
	case AFIIPv6:
		if ip.To4() != nil || len(ip) != net.IPv6len {
			return nil
		}
		return ip
	default:
		return nil
	}
}

func boolBit(v bool, bit uint8) uint8 {
	if v {
		return bit
	}
	return 0
}

func writeMapRequest(w *writer, r *MapRequest) error {
	if len(r.ITRRLOCs) == 0 || len(r.ITRRLOCs) > maxITRCount {
		return frameErrorf(KindBadCount, "Map-Request needs 1..%d ITR-RLOCs, got %d", maxITRCount, len(r.ITRRLOCs))
	}
	if len(r.EIDs) != len(r.ITRRLOCs)+1 {
		return frameErrorf(KindBadCount, "Map-Request EID count must equal ITR-RLOC count + 1")
	}
	if _, ok := r.ITRRLOCAFI.addrWidth(); !ok {
		return frameError(KindBadAFI, "ITR-RLOC AFI must be IPv4 or IPv6")
	}
	if _, ok := r.EIDAFI.addrWidth(); !ok {
		return frameError(KindBadAFI, "requested EID AFI must be IPv4 or IPv6")
	}
	if err := validateAFI(r.SourceEIDAFI); err != nil {
		return err
	}

	first := uint8(TypeMapRequest)<<4 |
		boolBit(r.Authoritative, 0x08) |
		boolBit(r.MapDataPresent, 0x04) |
		boolBit(r.Probe, 0x02) |
		boolBit(r.SMR, 0x01)
	irc := len(r.ITRRLOCs)
	second := uint8(irc<<3) |
		boolBit(r.SMRInvoked, 0x02) |
		boolBit(r.Pitr, 0x01) |
		boolBit(r.Referral, 0x04)
	w.u8(first)
	w.u8(second)
	w.u8(0)
	w.u8(0)
	w.u64(r.Nonce)

	if err := w.writeAddr(r.SourceEIDAFI, r.SourceEID); err != nil {
		return err
	}

	w.u16(uint16(r.ITRRLOCAFI))
	for _, ip := range r.ITRRLOCs {
		norm := normalizeAddr(r.ITRRLOCAFI, ip)
		if norm == nil {
			return frameError(KindBadAFI, "ITR-RLOC address width mismatch")
		}
		w.raw(norm)
	}

	w.u16(uint16(r.EIDAFI))
	for _, ip := range r.EIDs {
		norm := normalizeAddr(r.EIDAFI, ip)
		if norm == nil {
			return frameError(KindBadAFI, "requested EID address width mismatch")
		}
		w.raw(norm)
	}

	if r.MapDataPresent {
		if r.MapReply == nil {
			return frameError(KindBadFlags, "Map-Data-Present set but no embedded Map-Reply")
		}
		if err := writeMapReply(w, r.MapReply); err != nil {
			return err
		}
	}
	return nil
}

func writeMapReply(w *writer, r *MapReply) error {
	if len(r.Records) > maxRecordCount {
		return frameErrorf(KindBadCount, "too many Map-Reply records: %d", len(r.Records))
	}
	first := uint8(TypeMapReply)<<4 |
		boolBit(r.Security, 0x04) |
		boolBit(r.Probe, 0x02) |
		boolBit(r.Enra, 0x01)
	w.u8(first)
	w.u8(0)
	w.u8(0)
	w.u8(uint8(len(r.Records)))
	w.u64(r.Nonce)
	return writeRecords(w, r.Records)
}

// writeRegister serves both Map-Register and Map-Notify.
func writeRegister(w *writer, m any, isNotify bool) error {
	var (
		xTRPresent  bool
		nonce       uint64
		keyID       uint16
		authData    []byte
		xtr         uint128
		siteID      uint64
		records     []MapRecord
		proxy, want bool
	)
	if isNotify {
		n := m.(*MapNotify)
		xTRPresent, nonce, keyID, authData, xtr, siteID, records =
			n.XTRPresent, n.Nonce, n.KeyID, n.AuthData, n.XTRID, n.SiteID, n.Records
	} else {
		r := m.(*MapRegister)
		xTRPresent = true // Map-Register always carries the 16-byte xTR-ID + site-ID
		nonce, keyID, authData, xtr, siteID, records =
			r.Nonce, r.KeyID, r.AuthData, r.XTRID, r.SiteID, r.Records
		proxy, want = r.ProxyMapReply, r.WantNotify
	}
	if len(records) > maxRecordCount {
		return frameErrorf(KindBadCount, "too many records: %d", len(records))
	}
	if len(authData) > maxAuthDataBytes {
		return frameError(KindBadCount, "authentication data too large")
	}

	msgType := TypeMapRegister
	if isNotify {
		msgType = TypeMapNotify
	}
	first := uint8(msgType) << 4
	second := boolBit(xTRPresent, 0x80) | boolBit(want, 0x02) | boolBit(proxy, 0x01)
	w.u8(first)
	w.u8(second)
	w.u8(0)
	w.u8(uint8(len(records)))
	w.u64(nonce)
	w.u16(keyID)
	w.u16(uint16(len(authData)))
	w.raw(authData)
	if xTRPresent {
		w.u64(xtr.Hi)
		w.u64(xtr.Lo)
		w.u64(siteID)
	}
	return writeRecords(w, records)
}

func writeRecords(w *writer, records []MapRecord) error {
	for i := range records {
		if err := writeRecord(w, &records[i]); err != nil {
			return err
		}
	}
	return nil
}

func writeRecord(w *writer, rec *MapRecord) error {
	if int(rec.LocatorCount) != len(rec.Locators) {
		return frameError(KindBadCount, "LocatorCount field does not match the locator slice length")
	}
	if len(rec.Locators) > maxLocatorCount {
		return frameErrorf(KindBadCount, "too many locators: %d", len(rec.Locators))
	}
	if err := validateAFI(rec.EIDAFI); err != nil {
		return err
	}
	if rec.EIDAFI != AFINone {
		if err := checkMask(rec.EIDAFI, rec.MaskLen); err != nil {
			return err
		}
	}

	w.u32(rec.TTL)
	w.u8(rec.LocatorCount)
	w.u8(rec.MaskLen)
	flags := (rec.Action&0x07)<<5 | boolBit(rec.Authoritative, 0x10)
	w.u8(flags)
	versionByte := boolBit(rec.VersionPresent, 0x80) | uint8(rec.MapVersion>>8&0x7f)
	w.u8(versionByte)
	w.u8(uint8(rec.MapVersion))
	if err := w.writeAddr(rec.EIDAFI, rec.EID); err != nil {
		return err
	}
	for i := range rec.Locators {
		if err := writeLocator(w, &rec.Locators[i]); err != nil {
			return err
		}
	}
	return nil
}

func writeLocator(w *writer, loc *Locator) error {
	if _, ok := loc.AFI.addrWidth(); !ok {
		return frameError(KindBadAFI, "locator AFI must be IPv4 or IPv6")
	}
	norm := normalizeAddr(loc.AFI, loc.Addr)
	if norm == nil {
		return frameError(KindBadAFI, "locator address is empty")
	}
	flags := boolBit(loc.R, 0x80) | boolBit(loc.Probe, 0x40)
	w.u8(flags)
	w.u8(loc.Priority)
	w.u8(loc.Weight)
	w.u8(loc.MulticastPrio)
	w.u8(loc.MulticastWeight)
	w.u32(loc.Nonce)
	w.u16(uint16(loc.AFI))
	w.raw(norm)
	return nil
}
