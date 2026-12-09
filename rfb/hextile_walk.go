package rfb

// walkHextileForEncode performs the same validation as the incremental
// decoder's hextile state machine, but over a complete in-memory tile stream,
// so encoder input cannot emit frames the decoder would reject.
func walkHextileForEncode(in []byte, width, height uint16, cfg Config) (HextileInfo, error) {
	var st HextileInfo
	bpp := cfg.BytesPerPixel
	pos := 0
	need := func(n int) error {
		if n < 0 || pos+n > len(in) {
			return wrap(ErrTruncated, "hextile tile stream ends inside a tile")
		}
		return nil
	}

	for ty := 0; ty*hextileTile < int(height); ty++ {
		for tx := 0; tx*hextileTile < int(width); tx++ {
			tileW := hextileTile
			if r := int(width) - tx*hextileTile; r < tileW {
				tileW = r
			}
			tileH := hextileTile
			if r := int(height) - ty*hextileTile; r < tileH {
				tileH = r
			}
			st.Tiles++

			if err := need(1); err != nil {
				return st, err
			}
			mask := in[pos]
			pos++
			if mask&htMaskReserved != 0 {
				return st, wrap(ErrMalformed, "hextile reserved mask bits set")
			}
			if mask&htMaskRaw != 0 {
				if mask&htMaskAnySubrects != 0 ||
					mask&(htMaskBackground|htMaskForeground|htMaskSubrectCol) != 0 {
					return st, wrap(ErrMalformed, "hextile Raw tile must not carry subrectangle flags")
				}
				n, ok := mulChecked(uint64(tileW), uint64(tileH))
				if !ok {
					return st, wrap(ErrGeometryOverflow, "hextile raw tile size")
				}
				n, ok = mulChecked(n, uint64(bpp))
				if !ok || n > cfg.MaxBuffered {
					return st, wrap(ErrLimitExceeded, "hextile raw tile exceeds buffer cap")
				}
				if err := need(int(n)); err != nil {
					return st, err
				}
				pos += int(n)
				st.RawTiles++
				continue
			}

			if mask&htMaskBackground != 0 {
				if err := need(bpp); err != nil {
					return st, err
				}
				pos += bpp
			}
			if mask&htMaskForeground != 0 {
				if mask&htMaskAnySubrects == 0 {
					return st, wrap(ErrMalformed, "hextile ForegroundSpecified requires AnySubrects")
				}
				if err := need(bpp); err != nil {
					return st, err
				}
				pos += bpp
			}
			if mask&htMaskAnySubrects == 0 {
				continue
			}
			if err := need(1); err != nil {
				return st, err
			}
			count := int(in[pos])
			pos++
			if count == 0 {
				return st, wrap(ErrMalformed, "hextile AnySubrects with zero count")
			}
			if st.Subrects+count > cfg.MaxSubrects {
				return st, wrap(ErrLimitExceeded, "hextile subrectangle total exceeds cap")
			}
			per := 2
			if mask&htMaskSubrectCol != 0 {
				per = bpp + 2
			}
			for i := 0; i < count; i++ {
				if err := need(per); err != nil {
					return st, err
				}
				packed := in[pos+per-2:]
				sx, sy := int(packed[0]&0x0F), int(packed[1]&0x0F)
				w, h := int(packed[0]>>4)+1, int(packed[1]>>4)+1
				pos += per
				if sx+w > tileW || sy+h > tileH {
					return st, wrap(ErrOutsideViewport, "hextile subrectangle escapes tile")
				}
				st.Subrects++
			}
		}
	}
	if pos != len(in) {
		return st, wrap(ErrMalformed, "hextile stream has trailing bytes")
	}
	return st, nil
}
