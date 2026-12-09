package rfb

// walkZRLETiles fully validates an inflated ZRLE tile stream against the
// rectangle geometry, returning structural counts. It never allocates per
// pixel: the input is walked cursorially.
func walkZRLETiles(in []byte, width, height uint16, cpp, maxSubrects int) (zrleStats, error) {
	var st zrleStats
	pos := 0
	need := func(n int) error {
		if n < 0 {
			return wrap(ErrMalformed, "ZRLE negative read")
		}
		if pos+n > len(in) {
			return wrap(ErrTruncated, "ZRLE tile stream ends inside a tile")
		}
		return nil
	}

	for ty := 0; ty*zrleTileSize < int(height); ty++ {
		for tx := 0; tx*zrleTileSize < int(width); tx++ {
			tileW := zrleTileSize
			if r := int(width) - tx*zrleTileSize; r < tileW {
				tileW = r
			}
			tileH := zrleTileSize
			if r := int(height) - ty*zrleTileSize; r < tileH {
				tileH = r
			}
			st.tiles++

			if err := need(1); err != nil {
				return st, err
			}
			sub := in[pos]
			pos++

			switch sub {
			case 0:
				// Single palette index 0 fills the tile; no further bytes.
				continue
			case zrleRaw:
				pixels, ok := mulChecked(uint64(tileW), uint64(tileH))
				if !ok {
					return st, wrap(ErrGeometryOverflow, "ZRLE raw tile pixel count")
				}
				n, ok := mulChecked(pixels, uint64(cpp))
				if !ok {
					return st, wrap(ErrGeometryOverflow, "ZRLE raw tile byte count")
				}
				if err := need(int(n)); err != nil {
					return st, err
				}
				pos += int(n)
				st.rawTiles++
			case zrlePacked2, zrlePacked4, zrlePacked8:
				n, added, err := walkPackedSubrects(in, pos, sub, packedPaletteSize(sub), tileW, tileH, maxSubrects-st.subrects)
				if err != nil {
					return st, err
				}
				pos = n
				st.subrects += added
			default:
				if sub&zrlePaletteFlag == 0 {
					return st, wrap(ErrMalformed, "ZRLE invalid tile sub-encoding")
				}
				paletteColors := int(sub & zrlePaletteMask)
				if paletteColors == 0 {
					return st, wrap(ErrMalformed, "ZRLE palette tile with zero colors")
				}
				if paletteColors > 127 {
					return st, wrap(ErrMalformed, "ZRLE palette exceeds 127 colors")
				}
				paletteBytes, ok := mulChecked(uint64(paletteColors), uint64(cpp))
				if !ok {
					return st, wrap(ErrGeometryOverflow, "ZRLE palette byte count")
				}
				if err := need(int(paletteBytes)); err != nil {
					return st, err
				}
				pos += int(paletteBytes)

				if err := need(1); err != nil {
					return st, err
				}
				tileEnc := in[pos]
				pos++
				switch tileEnc {
				case 0:
					if paletteColors <= 0 {
						return st, wrap(ErrMalformed, "ZRLE solid tile without palette")
					}
				case zrleRaw:
					pixels, ok := mulChecked(uint64(tileW), uint64(tileH))
					if !ok {
						return st, wrap(ErrGeometryOverflow, "ZRLE palette raw tile pixel count")
					}
					n, ok := mulChecked(pixels, uint64(cpp))
					if !ok {
						return st, wrap(ErrGeometryOverflow, "ZRLE palette raw tile byte count")
					}
					if err := need(int(n)); err != nil {
						return st, err
					}
					pos += int(n)
					st.rawTiles++
				case zrlePacked2, zrlePacked4, zrlePacked8:
					if packedPaletteSize(tileEnc) < paletteColors {
						return st, wrap(ErrMalformed, "ZRLE packed sub-encoding too narrow for palette")
					}
					n, added, err := walkPackedSubrects(in, pos, tileEnc, paletteColors, tileW, tileH, maxSubrects-st.subrects)
					if err != nil {
						return st, err
					}
					pos = n
					st.subrects += added
				default:
					return st, wrap(ErrMalformed, "ZRLE invalid palette tile sub-encoding")
				}
			}
		}
	}
	if pos != len(in) {
		return st, wrap(ErrMalformed, "ZRLE tile stream has trailing bytes")
	}
	return st, nil
}

func packedPaletteSize(sub byte) int {
	switch sub {
	case zrlePacked2:
		return 2
	case zrlePacked4:
		return 4
	case zrlePacked8:
		return 16
	default:
		return 0
	}
}

// walkPackedSubrects validates one run of bit-packed subrectangles and returns
// the new cursor and the validated subrectangle count. paletteColors is the
// legal upper bound (exclusive) for each bit-packed palette index; budget is
// the remaining allowed subrectangle count.
func walkPackedSubrects(in []byte, pos int, sub byte, paletteColors, tileW, tileH, budget int) (int, int, error) {
	if budget <= 0 {
		return pos, 0, wrap(ErrLimitExceeded, "ZRLE subrectangle total exceeds cap")
	}
	if pos >= len(in) {
		return pos, 0, wrap(ErrTruncated, "ZRLE missing subrectangle count")
	}
	count := int(in[pos])
	pos++
	if count == 0 {
		return pos, 0, wrap(ErrMalformed, "ZRLE packed subrectangle run with zero count")
	}
	if count > budget {
		return pos, 0, wrap(ErrLimitExceeded, "ZRLE subrectangle total exceeds cap")
	}

	bits := 0
	switch sub {
	case zrlePacked2:
		bits = 1
	case zrlePacked4:
		bits = 2
	case zrlePacked8:
		bits = 4
	default:
		return pos, 0, wrap(ErrMalformed, "ZRLE invalid packed sub-encoding")
	}
	if paletteColors <= 0 || paletteColors > (1<<bits) {
		return pos, 0, wrap(ErrMalformed, "ZRLE packed sub-encoding palette mismatch")
	}

	indexBits := uint64(count) * uint64(bits)
	indexBytes := (indexBits + 7) / 8
	geomBytes, ok := mulChecked(uint64(count), 2)
	if !ok {
		return pos, 0, wrap(ErrGeometryOverflow, "ZRLE subrectangle run size")
	}
	if pos > len(in) || indexBytes+geomBytes > uint64(len(in)-pos) {
		return pos, 0, wrap(ErrTruncated, "ZRLE packed subrectangle run truncated")
	}

	// Palette indices arrive as a big-endian bit stream, MSB first.
	bitPos := 0
	for i := 0; i < count; i++ {
		idx := 0
		for b := 0; b < bits; b++ {
			byteIdx := bitPos / 8
			bitOff := 7 - bitPos%8
			idx = idx<<1 | int((in[pos+byteIdx]>>bitOff)&1)
			bitPos++
		}
		if idx >= paletteColors {
			return pos, 0, wrap(ErrMalformed, "ZRLE palette index out of range")
		}
	}
	pos += int(indexBytes)

	for i := 0; i < count; i++ {
		sx := int(in[pos] & 0x0F)
		sy := int(in[pos+1] & 0x0F)
		w := int(in[pos]>>4) + 1
		h := int(in[pos+1]>>4) + 1
		pos += 2
		if sx+w > tileW || sy+h > tileH {
			return pos, 0, wrap(ErrOutsideViewport, "ZRLE subrectangle escapes tile")
		}
	}
	return pos, count, nil
}
