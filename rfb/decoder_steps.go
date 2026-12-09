package rfb

func (d *Decoder) stepMsg() (more bool, events []Event, err error) {
	if d.avail() < 4 {
		return false, nil, nil
	}
	hdr := d.take(4)
	switch hdr[0] {
	case MsgFramebufferUpdate:
		if hdr[1] != 0 {
			d.hasPadding = true
		}
		n := d.u16(hdr[2:4])
		if int(n) > d.cfg.MaxRectangles {
			return false, nil, wrap(ErrLimitExceeded, "rectangle count exceeds MaxRectangles")
		}
		d.updateID++
		d.rectTotal = int(n)
		d.rectIndex = 0
		d.phase = phFBHeader
		return true, nil, nil
	case MsgSetColourMapEntries:
		if hdr[1] != 0 {
			return false, nil, wrap(ErrMalformed, "SetColourMapEntries padding must be zero")
		}
		d.cmFirst = d.u16(hdr[2:4])
		d.phase = phCMHeader
		return true, nil, nil
	default:
		return false, nil, wrap(ErrUnknownMessage, "unsupported server message type byte")
	}
}

func (d *Decoder) stepFBHeader() (more bool, events []Event, err error) {
	if d.rectIndex >= d.rectTotal {
		ev := &FramebufferUpdateEvent{
			UpdateID:   d.updateID,
			Count:      d.rectTotal,
			HasPadding: d.hasPadding,
		}
		d.hasPadding = false
		d.phase = phMsg
		return true, []Event{ev}, nil
	}
	d.phase = phRectHeader
	return true, nil, nil
}

func (d *Decoder) stepCMHeader() (more bool, events []Event, err error) {
	if d.avail() < 2 {
		return false, nil, nil
	}
	count := int(d.u16(d.take(2)))
	if count == 0 {
		return false, nil, wrap(ErrMalformed, "SetColourMapEntries with zero entries")
	}
	if count > d.cfg.MaxColourMapEntries {
		return false, nil, wrap(ErrLimitExceeded, "colour map entries exceed cap")
	}
	if uint32(d.cmFirst)+uint32(count) > uint32(maxColourMapIndex) {
		return false, nil, wrap(ErrGeometryOverflow, "colour map index range exceeds 16 bits")
	}
	need, ok := mulChecked(uint64(count), 6)
	if !ok || need > d.cfg.MaxBuffered {
		return false, nil, wrap(ErrLimitExceeded, "colour map payload exceeds buffer cap")
	}
	d.cmCount = count
	d.cmLeft = int(need)
	d.phase = phCMData
	return true, nil, nil
}

func (d *Decoder) stepCMData() (more bool, events []Event, err error) {
	if d.avail() < d.cmLeft {
		return false, nil, nil
	}
	d.take(d.cmLeft)
	ev := &ColourMapEvent{
		FirstColour: d.cmFirst,
		Count:       d.cmCount,
		Bytes:       d.cmCount * 6,
	}
	d.cmLeft = 0
	d.phase = phMsg
	return true, []Event{ev}, nil
}

func (d *Decoder) stepRectHeader() (more bool, events []Event, err error) {
	if d.avail() < 12 {
		return false, nil, nil
	}
	h := d.take(12)
	x, y := d.u16(h[0:2]), d.u16(h[2:4])
	w, height := d.u16(h[4:6]), d.u16(h[6:8])
	enc := d.i32(h[8:12])
	if w == 0 || height == 0 {
		return false, nil, wrap(ErrMalformed, "zero-area rectangle")
	}
	if err := checkGeometry(d.cfg, x, y, w, height); err != nil {
		return false, nil, err
	}
	d.cur = RectEvent{
		UpdateID: d.updateID,
		Index:    d.rectIndex,
		X:        x,
		Y:        y,
		Width:    w,
		Height:   height,
		Encoding: enc,
	}
	switch enc {
	case EncRaw:
		need, ok := mulChecked(uint64(w), uint64(height))
		if !ok {
			return false, nil, wrap(ErrGeometryOverflow, "raw pixel count overflow")
		}
		need, ok = mulChecked(need, uint64(d.cfg.BytesPerPixel))
		if !ok || need > d.cfg.MaxBuffered {
			return false, nil, wrap(ErrLimitExceeded, "raw payload exceeds buffer cap")
		}
		d.runLeft = int(need)
		d.phase = phRaw
	case EncCopyRect:
		d.phase = phCopyRect
	case EncRRE:
		d.phase = phRREHeader
	case EncHextile:
		d.initHextile(w, height)
		d.phase = phHextile
	case EncZRLE:
		d.phase = phZRLEHeader
	default:
		return false, nil, wrap(ErrUnsupportedEncoding, "unknown rectangle encoding id")
	}
	return true, nil, nil
}

func (d *Decoder) stepRaw() (more bool, events []Event, err error) {
	if d.avail() < d.runLeft {
		return false, nil, nil
	}
	info := &RawInfo{Bytes: d.runLeft}
	if d.cfg.CapturePayloads {
		info.Pixels = d.copyTake(d.runLeft)
	} else {
		d.take(d.runLeft)
	}
	d.runLeft = 0
	d.cur.Raw = info
	return d.finishRect()
}

func (d *Decoder) stepCopyRect() (more bool, events []Event, err error) {
	if d.avail() < 4 {
		return false, nil, nil
	}
	src := d.take(4)
	sx, sy := d.u16(src[0:2]), d.u16(src[2:4])
	if err := checkGeometry(d.cfg, sx, sy, d.cur.Width, d.cur.Height); err != nil {
		return false, nil, err
	}
	d.cur.CopyRect = &CopyRectInfo{SrcX: sx, SrcY: sy}
	return d.finishRect()
}
