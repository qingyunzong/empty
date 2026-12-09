package rfb

func (d *Decoder) avail() int { return len(d.buf) - d.off }

func (d *Decoder) take(n int) []byte {
	b := d.buf[d.off : d.off+n]
	d.off += n
	if d.off == len(d.buf) {
		// Whole retained input consumed: release the backing array.
		d.buf = nil
		d.off = 0
	}
	return b
}

func (d *Decoder) u16(b []byte) uint16 { return uint16(b[0])<<8 | uint16(b[1]) }

func (d *Decoder) u32(b []byte) uint32 {
	return uint32(b[0])<<24 | uint32(b[1])<<16 | uint32(b[2])<<8 | uint32(b[3])
}

func (d *Decoder) i32(b []byte) int32 { return int32(d.u32(b)) }

func (d *Decoder) copyTake(n int) []byte {
	src := d.take(n)
	out := make([]byte, n)
	copy(out, src)
	return out
}

func (d *Decoder) emitRect() Event {
	ev := d.cur
	d.rectIndex++
	return &ev
}

// finishRect closes the current rectangle and returns the state machine to the
// update boundary so the next rectangle can begin.
func (d *Decoder) finishRect() (more bool, events []Event, err error) {
	events = append(events, d.emitRect())
	d.phase = phFBHeader
	return true, events, nil
}

// step performs a single state-machine transition. more=false means the
// remaining buffer cannot complete the current phase (transient truncation);
// a non-nil error is a permanent protocol violation.
func (d *Decoder) step() (more bool, events []Event, err error) {
	switch d.phase {
	case phMsg:
		return d.stepMsg()
	case phFBHeader:
		return d.stepFBHeader()
	case phCMHeader:
		return d.stepCMHeader()
	case phCMData:
		return d.stepCMData()
	case phRectHeader:
		return d.stepRectHeader()
	case phRaw:
		return d.stepRaw()
	case phCopyRect:
		return d.stepCopyRect()
	case phRREHeader:
		return d.stepRREHeader()
	case phRRESubs:
		return d.stepRRESubs()
	case phHextile:
		return d.stepHextile()
	case phZRLEHeader:
		return d.stepZRLEHeader()
	case phZRLEData:
		return d.stepZRLEData()
	default:
		return false, nil, wrap(ErrMalformed, "unknown decoder phase")
	}
}
