package ethercat

// Datagram is one decoded EtherCAT datagram. The Data slice aliases the
// caller-supplied frame buffer (DecodeFrame) or the StreamDecoder internal
// buffer and is valid only until the next decode call; use Clone to retain it.
type Datagram struct {
	Command Command
	Index   uint8
	// Address holds the 32-bit wire address. For logical commands it is the
	// logical address; for physical commands the low 16 bits are the register
	// offset and the high 16 bits are the station/auto-increment field.
	Address uint32
	// DataLen is the 11-bit length (0-2047).
	DataLen uint16
	// More is the M flag in the high bit of header byte 7 (1-based).
	More bool
	// IRQ is the 16-bit EtherCAT event request register field (reserved 0).
	IRQ uint16
	// Data is a zero-copy view of the payload.
	Data []byte
	// WKC is the working counter trailing the payload.
	WKC uint16
}

// Offset returns the 16-bit register offset for physically addressed
// datagrams; behavior is unspecified for logical commands.
func (d *Datagram) Offset() uint16 { return uint16(d.Address) }

// Station returns the configured station address (high address word) for
// configured physical datagrams.
func (d *Datagram) Station() uint16 { return uint16(d.Address >> 16) }

// AutoIncrement returns the auto-increment value (high address word) for
// auto-increment physical datagrams.
func (d *Datagram) AutoIncrement() uint16 { return uint16(d.Address >> 16) }

// LogicalAddress returns the 32-bit logical (FMMU) address.
func (d *Datagram) LogicalAddress() uint32 { return d.Address }

// TotalLen returns the wire length of this datagram including its 10-byte
// header, payload and 2-byte WKC.
func (d *Datagram) TotalLen() int {
	return DatagramHeaderLen + int(d.DataLen) + WKCLen
}

// CheckWKC compares the observed WKC against the topology-derived expectation
// and wraps ErrWKC on mismatch. It returns nil for an expected counter of 0.
func (d *Datagram) CheckWKC(participants int) error {
	want, ok := ExpectedWKC(d.Command, participants)
	if !ok {
		return &FrameError{Datagram: int(d.Index), Op: "wkc", Err: ErrWKC}
	}
	if want != 0 && d.WKC != want {
		return &FrameError{Datagram: int(d.Index), Op: "wkc", Err: ErrWKC}
	}
	return nil
}

// Clone returns an independent copy of the datagram payload so it outlives
// the decoder buffer. Header scalar fields are copied by value.
func (d *Datagram) Clone() Datagram {
	cp := *d
	if len(d.Data) != 0 {
		cp.Data = append(make([]byte, 0, len(d.Data)), d.Data...)
	}
	return cp
}

// EncodeDatagram writes one datagram. The M flag is supplied explicitly so
// callers encode a complete chain without mutating inputs.
func EncodeDatagram(dst []byte, d *Datagram, more bool) (int, error) {
	if d == nil {
		return 0, ErrTruncated
	}
	if !d.Command.Valid() {
		return 0, ErrUnknownCommand
	}
	if len(d.Data) > MaxDataLen {
		return 0, ErrOversized
	}
	n := DatagramHeaderLen + len(d.Data) + WKCLen
	if len(dst) < n {
		return 0, ErrTruncated
	}
	dst[0] = byte(d.Command)
	dst[1] = d.Index
	putUint32(dst[2:6], d.Address)
	flags := uint16(len(d.Data))
	if more {
		flags |= 1 << 15
	}
	putUint16(dst[6:8], flags)
	putUint16(dst[8:10], d.IRQ)
	copy(dst[10:], d.Data)
	putUint16(dst[10+len(d.Data):], d.WKC)
	return n, nil
}

// EncodedDatagramLen reports the wire length needed for a datagram payload.
func EncodedDatagramLen(payload int) (int, error) {
	if payload < 0 {
		return 0, ErrOversized
	}
	if payload > MaxDataLen {
		return 0, ErrOversized
	}
	return DatagramHeaderLen + payload + WKCLen, nil
}

// checkDatagram validates command, addressing bounds and distributed-clock
// alignment. It never dereferences d.Data; only scalar header fields matter.
func checkDatagram(d *Datagram, p *Policy) error {
	if p.AllowUnknownCommands {
		if d.Command > 0x0F {
			return ErrUnknownCommand
		}
	} else if !d.Command.Valid() {
		return ErrUnknownCommand
	}
	if d.DataLen > MaxDataLen {
		return ErrOversized
	}
	if d.Command == CmdNOP {
		return nil
	}
	if d.Command.IsLogical() {
		if uint64(d.Address)+uint64(d.DataLen) > 0x1_0000_0000 {
			return ErrAddressOverflow
		}
		return nil
	}
	if d.Command.IsPhysical() {
		offset := uint64(d.Offset())
		if offset+uint64(d.DataLen) > 0x1_0000 {
			return ErrAddressOverflow
		}
		if !p.AllowUnalignedDC &&
			offset >= dcWindowStart && offset < dcWindowEnd &&
			(offset&1 != 0 || d.DataLen&1 != 0) {
			return ErrAlignment
		}
	}
	return nil
}

func putUint16(b []byte, v uint16) {
	b[0] = byte(v)
	b[1] = byte(v >> 8)
}

func putUint32(b []byte, v uint32) {
	b[0] = byte(v)
	b[1] = byte(v >> 8)
	b[2] = byte(v >> 16)
	b[3] = byte(v >> 24)
}
