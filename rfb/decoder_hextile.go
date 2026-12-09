package rfb

// Hextile mask bits (RFC 6143 section 7.7.4).
const (
	htMaskRaw         byte = 1 << 0
	htMaskBackground  byte = 1 << 1
	htMaskForeground  byte = 1 << 2
	htMaskAnySubrects byte = 1 << 3
	htMaskSubrectCol  byte = 1 << 4
	htMaskReserved    byte = 0xE0
	hextileTile            = 16
)

func (d *Decoder) initHextile(w, h uint16) {
	d.ht = htState{
		phase: htMask,
		tileW: int(w),
		tileH: int(h),
	}
	d.htStats = HextileInfo{}
}

func (d *Decoder) stepHextile() (more bool, events []Event, err error) {
	switch d.ht.phase {
	case htMask:
		return d.htDoMask()
	case htRaw:
		return d.htDoRaw()
	case htBgFg:
		return d.htDoBgFg()
	case htSubCount:
		return d.htDoSubCount()
	case htSub:
		return d.htDoSub()
	default:
		return false, nil, wrap(ErrMalformed, "unknown hextile sub-state")
	}
}

func (d *Decoder) htCurTileSize() (w, h int) {
	tx, ty := d.ht.tileX, d.ht.tileY
	w = hextileTile
	if r := d.ht.tileW - tx*hextileTile; r < w {
		w = r
	}
	h = hextileTile
	if r := d.ht.tileH - ty*hextileTile; r < h {
		h = r
	}
	return w, h
}

func (d *Decoder) htDoMask() (more bool, events []Event, err error) {
	if d.avail() < 1 {
		return false, nil, nil
	}
	mask := d.take(1)[0]
	if mask&htMaskReserved != 0 {
		return false, nil, wrap(ErrMalformed, "hextile reserved mask bits set")
	}
	if mask&htMaskRaw != 0 {
		if mask&htMaskAnySubrects != 0 ||
			mask&(htMaskBackground|htMaskForeground|htMaskSubrectCol) != 0 {
			return false, nil, wrap(ErrMalformed, "hextile Raw tile must not carry subrectangle flags")
		}
		d.ht.mask = mask
		tw, th := d.htCurTileSize()
		need, ok := mulChecked(uint64(tw), uint64(th))
		if !ok {
			return false, nil, wrap(ErrGeometryOverflow, "hextile raw tile size overflow")
		}
		need, ok = mulChecked(need, uint64(d.cfg.BytesPerPixel))
		if !ok || need > d.cfg.MaxBuffered {
			return false, nil, wrap(ErrLimitExceeded, "hextile raw tile exceeds buffer cap")
		}
		d.ht.rawLeft = int(need)
		d.ht.phase = htRaw
		return true, nil, nil
	}
	d.ht.mask = mask
	d.ht.bgFgLeft = 0
	if mask&htMaskBackground != 0 {
		d.ht.bgFgLeft += d.cfg.BytesPerPixel
	}
	if mask&htMaskForeground != 0 {
		if mask&htMaskAnySubrects == 0 {
			return false, nil, wrap(ErrMalformed, "hextile ForegroundSpecified requires AnySubrects")
		}
		d.ht.bgFgLeft += d.cfg.BytesPerPixel
	}
	if d.ht.bgFgLeft > 0 {
		d.ht.phase = htBgFg
		return true, nil, nil
	}
	d.ht.phase = htSubCount
	return d.htDoSubCount()
}

func (d *Decoder) htDoRaw() (more bool, events []Event, err error) {
	if d.avail() < d.ht.rawLeft {
		return false, nil, nil
	}
	d.take(d.ht.rawLeft)
	d.ht.rawLeft = 0
	d.ht.rawTiles++
	return d.htFinishTile()
}

func (d *Decoder) htDoBgFg() (more bool, events []Event, err error) {
	if d.avail() < d.ht.bgFgLeft {
		return false, nil, nil
	}
	d.take(d.ht.bgFgLeft)
	d.ht.bgFgLeft = 0
	d.ht.phase = htSubCount
	return d.htDoSubCount()
}

func (d *Decoder) htDoSubCount() (more bool, events []Event, err error) {
	if d.ht.mask&htMaskAnySubrects == 0 {
		return d.htFinishTile()
	}
	if d.avail() < 1 {
		return false, nil, nil
	}
	n := int(d.take(1)[0])
	if n == 0 {
		return false, nil, wrap(ErrMalformed, "hextile AnySubrects with zero count")
	}
	if d.htStats.Subrects+n > d.cfg.MaxSubrects {
		return false, nil, wrap(ErrLimitExceeded, "hextile subrectangle total exceeds cap")
	}
	d.ht.subCount = n
	d.ht.phase = htSub
	return true, nil, nil
}

func (d *Decoder) htDoSub() (more bool, events []Event, err error) {
	per := 2
	if d.ht.mask&htMaskSubrectCol != 0 {
		per = d.cfg.BytesPerPixel + 2
	}
	if d.avail() < per {
		return false, nil, nil
	}
	b := d.take(per)
	packed := b[per-2:]
	sx := int(packed[0] & 0x0F)
	sy := int(packed[1] & 0x0F)
	tw, th := d.htCurTileSize()
	subW := int(packed[0] >> 4)
	subH := int(packed[1] >> 4)
	if sx+subW+1 > tw || sy+subH+1 > th {
		return false, nil, wrap(ErrOutsideViewport, "hextile subrectangle escapes tile")
	}
	d.htStats.Subrects++
	d.ht.subCount--
	if d.ht.subCount > 0 {
		return true, nil, nil
	}
	return d.htFinishTile()
}

func (d *Decoder) htFinishTile() (more bool, events []Event, err error) {
	d.ht.phase = htMask
	d.htStats.Tiles++
	d.ht.tileX++
	if d.ht.tileX*hextileTile >= d.ht.tileW {
		d.ht.tileX = 0
		d.ht.tileY++
	}
	if d.ht.tileY*hextileTile >= d.ht.tileH {
		d.htStats.RawTiles = d.ht.rawTiles
		stats := d.htStats
		d.cur.Hextile = &stats
		d.ht = htState{}
		return d.finishRect()
	}
	return true, nil, nil
}
