package rfb

func (d *Decoder) stepRREHeader() (more bool, events []Event, err error) {
	head := 4 + d.cfg.BytesPerPixel
	if d.avail() < head {
		return false, nil, nil
	}
	h := d.take(head)
	subs := d.u32(h[0:4])
	if subs > uint32(d.cfg.MaxSubrects) {
		return false, nil, wrap(ErrLimitExceeded, "RRE subrectangle count exceeds cap")
	}
	per := uint64(d.cfg.BytesPerPixel + 8)
	total, ok := mulChecked(uint64(subs), per)
	if !ok {
		return false, nil, wrap(ErrGeometryOverflow, "RRE substream size overflow")
	}
	total += uint64(head)
	if total > d.cfg.MaxRRESize || total > d.cfg.MaxBuffered {
		return false, nil, wrap(ErrLimitExceeded, "RRE substream exceeds carrier cap")
	}
	d.rreSubs = int(subs)
	d.runLeft = int(subs) // remember original count for the emitted event
	d.phase = phRRESubs
	return true, nil, nil
}

func (d *Decoder) stepRRESubs() (more bool, events []Event, err error) {
	if d.rreSubs == 0 {
		d.cur.RRE = &RREInfo{Subrects: d.runLeft}
		d.runLeft = 0
		return d.finishRect()
	}
	need := d.cfg.BytesPerPixel + 8
	if d.avail() < need {
		return false, nil, nil
	}
	s := d.take(need)
	x, y := d.u16(s[d.cfg.BytesPerPixel:]), d.u16(s[d.cfg.BytesPerPixel+2:])
	w, h := d.u16(s[d.cfg.BytesPerPixel+4:]), d.u16(s[d.cfg.BytesPerPixel+6:])
	if w == 0 || h == 0 {
		return false, nil, wrap(ErrMalformed, "RRE zero-area subrectangle")
	}
	if uint32(x)+uint32(w) > uint32(d.cur.Width) ||
		uint32(y)+uint32(h) > uint32(d.cur.Height) {
		return false, nil, wrap(ErrOutsideViewport, "RRE subrectangle escapes parent rectangle")
	}
	d.rreSubs--
	return true, nil, nil
}
