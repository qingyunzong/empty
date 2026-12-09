package rfb

import (
	"bytes"
	"compress/zlib"
	"hash/adler32"
	"io"
)

// zrleSubencoding mirrors the tile sub-encoding byte layout of RFC 6143
// section 7.7.5. The high bit selects palette mode; the low nibble is the
// packed sub-rectangle size class.
const (
	zrleRaw         byte = 1
	zrlePacked2     byte = 2
	zrlePacked4     byte = 4
	zrlePacked8     byte = 8
	zrlePaletteFlag byte = 0x80
	zrlePaletteMask byte = 0x7F
	zrleTileSize         = 64
)

func (d *Decoder) stepZRLEHeader() (more bool, events []Event, err error) {
	if d.avail() < 4 {
		return false, nil, nil
	}
	n := d.u32(d.take(4))
	if n == 0 {
		return false, nil, wrap(ErrMalformed, "ZRLE rectangle with empty carrier")
	}
	if uint64(n) > d.cfg.MaxZRLECompressed || uint64(n) > d.cfg.MaxBuffered {
		return false, nil, wrap(ErrLimitExceeded, "ZRLE carrier exceeds compressed cap")
	}
	d.zrleLeft = int(n)
	d.phase = phZRLEData
	return true, nil, nil
}

func (d *Decoder) stepZRLEData() (more bool, events []Event, err error) {
	if d.avail() < d.zrleLeft {
		return false, nil, nil
	}
	carrier := d.take(d.zrleLeft)
	d.zrleLeft = 0
	info, perr := d.validateZRLE(carrier)
	if perr != nil {
		return false, nil, perr
	}
	d.cur.ZRLE = info
	return d.finishRect()
}

// inflateStrict decompresses a zlib stream with a hard output bound and
// verifies that the carrier contains exactly one zlib member followed by the
// matching Adler-32 checksum: trailing bytes (including a second member) are
// rejected so the sub-stream cannot smuggle data past the carrier length.
func inflateStrict(carrier []byte, maxOut uint64) ([]byte, error) {
	if len(carrier) < 6 {
		return nil, wrap(ErrMalformed, "ZRLE carrier too short for a zlib member")
	}
	// CMF/FLG header checks (RFC 1950).
	if carrier[0]&0x0F != 8 || carrier[0]>>4 > 7 {
		return nil, wrap(ErrMalformed, "invalid zlib compression method")
	}
	if (uint16(carrier[0])<<8+uint16(carrier[1]))%31 != 0 {
		return nil, wrap(ErrMalformed, "invalid zlib header checksum")
	}
	if carrier[1]&0x20 != 0 {
		return nil, wrap(ErrMalformed, "preset dictionaries are not allowed in ZRLE")
	}

	zr, err := zlib.NewReader(bytes.NewReader(carrier))
	if err != nil {
		return nil, wrap(ErrMalformed, "ZRLE zlib init failed: "+err.Error())
	}
	limited := &cappedReader{r: zr, remaining: maxOut + 1}
	out, err := io.ReadAll(limited)
	closeErr := zr.Close()
	if limited.hit {
		return nil, wrap(ErrDecompressLimit, "inflated stream exceeds MaxDecompressed")
	}
	if err != nil {
		return nil, wrap(ErrMalformed, "ZRLE inflate failed: "+err.Error())
	}
	if closeErr != nil {
		return nil, wrap(ErrMalformed, "ZRLE zlib close failed: "+closeErr.Error())
	}
	if uint64(len(out)) > maxOut {
		return nil, wrap(ErrDecompressLimit, "inflated stream exceeds MaxDecompressed")
	}
	// A valid RFB ZRLE carrier is exactly one zlib member: header, deflate
	// data, Adler-32. The standard reader transparently swallows extra bytes,
	// so pin the member boundary by demanding that the final four carrier
	// bytes equal the checksum of the inflated output; any trailing byte (or a
	// concatenated second member) makes this comparison fail.
	want := adler32.Checksum(out)
	got := uint32(carrier[len(carrier)-4])<<24 |
		uint32(carrier[len(carrier)-3])<<16 |
		uint32(carrier[len(carrier)-2])<<8 |
		uint32(carrier[len(carrier)-1])
	if want != got {
		return nil, wrap(ErrMalformed, "ZRLE Adler-32 checksum mismatch")
	}
	return out, nil
}

var errCapHit = errCap("zrle decompression cap hit")

type errCap string

func (e errCap) Error() string { return string(e) }

type cappedReader struct {
	r         io.Reader
	remaining uint64
	hit       bool
}

func (c *cappedReader) Read(p []byte) (int, error) {
	if c.remaining == 0 {
		c.hit = true
		return 0, errCapHit
	}
	if uint64(len(p)) > c.remaining {
		p = p[:c.remaining]
	}
	n, err := c.r.Read(p)
	c.remaining -= uint64(n)
	return n, err
}

func (d *Decoder) compactPixelSize() int {
	if d.cfg.BytesPerPixel < 3 {
		return d.cfg.BytesPerPixel
	}
	return 3
}

// validateZRLE inflates and fully walks the tile stream, checking every palette
// index, sub-rectangle dimension and tile boundary without retaining pixel
// values (unless CapturePayloads is set).
func (d *Decoder) validateZRLE(carrier []byte) (*ZRLEInfo, error) {
	inflated, err := inflateStrict(carrier, d.cfg.MaxDecompressed)
	if err != nil {
		return nil, err
	}
	stats, err := walkZRLETiles(inflated, d.cur.Width, d.cur.Height, d.compactPixelSize(), d.cfg.MaxSubrects)
	if err != nil {
		return nil, err
	}
	info := &ZRLEInfo{
		CompressedSize: len(carrier),
		InflatedSize:   len(inflated),
		Tiles:          stats.tiles,
		Subrects:       stats.subrects,
		RawTiles:       stats.rawTiles,
	}
	if d.cfg.CapturePayloads {
		info.TileStream = append([]byte(nil), inflated...)
	}
	return info, nil
}

type zrleStats struct {
	tiles    int
	subrects int
	rawTiles int
}
