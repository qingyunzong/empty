package binlog

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
)

func (d *Decoder) decodeFormatDescription(ev *FormatDescriptionEvent, raw []byte) error {
	bodyEnd, alg, hasChecksum, checksum, err := d.formatLayout(raw)
	if err != nil {
		return err
	}
	body := raw[commonHeaderSize:bodyEnd]
	if len(body) < 57 {
		return fmt.Errorf("%w: body is %d bytes, need at least 57",
			ErrFormatDescription, len(body))
	}
	ev.BinlogVersion = binary.LittleEndian.Uint16(body[0:2])
	if ev.BinlogVersion != 4 {
		return fmt.Errorf("%w: unsupported binlog version %d",
			ErrFormatDescription, ev.BinlogVersion)
	}
	ev.ServerVersion = string(body[2:52])
	ev.CreateTimestamp = binary.LittleEndian.Uint32(body[52:56])
	ev.HeaderLength = body[56]
	if ev.HeaderLength != commonHeaderSize {
		return fmt.Errorf("%w: header length %d, want %d",
			ErrFormatDescription, ev.HeaderLength, commonHeaderSize)
	}
	if len(body) == 57 {
		return fmt.Errorf("%w: empty post-header length table", ErrFormatDescription)
	}
	ev.PostHeaderLengths = body[57:]
	if len(ev.PostHeaderLengths) > 255 {
		return fmt.Errorf("%w: post-header table has %d entries",
			ErrFormatDescription, len(ev.PostHeaderLengths))
	}
	if len(ev.PostHeaderLengths) < int(TABLE_MAP_EVENT) {
		return fmt.Errorf("%w: post-header table has %d entries, need at least %d",
			ErrFormatDescription, len(ev.PostHeaderLengths), int(TABLE_MAP_EVENT))
	}
	ev.ChecksumAlgorithm = alg
	ev.ChecksumEnabled = hasChecksum
	ev.Checksum = checksum
	ev.ChecksumVerified = hasChecksum && d.opts.ChecksumMode != ChecksumDisabled

	d.fde = ev
	d.tables = make(map[uint64]*TableMapEvent)
	d.checksumActive = hasChecksum
	return nil
}

func (d *Decoder) formatLayout(raw []byte) (bodyEnd int, alg byte, hasChecksum bool, checksum uint32, err error) {
	if len(raw) < commonHeaderSize+57 {
		return 0, 0, false, 0, fmt.Errorf("%w: FDE is only %d bytes",
			ErrFormatDescription, len(raw))
	}
	switch d.opts.ChecksumMode {
	case ChecksumDisabled:
		if len(raw) >= commonHeaderSize+57+5 && raw[len(raw)-5] <= 1 {
			want := binary.LittleEndian.Uint32(raw[len(raw)-4:])
			if raw[len(raw)-5] == 1 || want == crc32.ChecksumIEEE(raw[:len(raw)-4]) {
				return len(raw) - 5, 1, true, want, nil
			}
		}
		return len(raw), 0, false, 0, nil
	case ChecksumRequired:
		if len(raw) < commonHeaderSize+57+5 {
			return 0, 0, false, 0, fmt.Errorf("%w: FDE has no CRC-32 trailer",
				ErrChecksumMissing)
		}
		alg = raw[len(raw)-5]
		if alg != 1 {
			return 0, 0, false, 0, fmt.Errorf("%w: FDE checksum algorithm is %d",
				ErrChecksumMissing, alg)
		}
		want := binary.LittleEndian.Uint32(raw[len(raw)-4:])
		got := crc32.ChecksumIEEE(raw[:len(raw)-4])
		if want != got {
			return 0, 0, false, 0, fmt.Errorf("%w: stored=%08x computed=%08x",
				ErrChecksum, want, got)
		}
		return len(raw) - 5, alg, true, want, nil
	default:
		// The algorithm descriptor immediately precedes the CRC-32 trailer.
		// A descriptor of 1 is unambiguous. A descriptor of 0 with a matching
		// trailer is also accepted (some encoders flip the descriptor while
		// leaving the trailer intact).
		if len(raw) >= commonHeaderSize+57+5 && raw[len(raw)-5] <= 1 {
			want := binary.LittleEndian.Uint32(raw[len(raw)-4:])
			got := crc32.ChecksumIEEE(raw[:len(raw)-4])
			if want != got {
				if raw[len(raw)-5] == 0 {
					return len(raw), 0, false, 0, nil
				}
				return 0, 0, false, 0, fmt.Errorf("%w: stored=%08x computed=%08x",
					ErrChecksum, want, got)
			}
			return len(raw) - 5, 1, true, want, nil
		}
		return len(raw), 0, false, 0, nil
	}
}

func (d *Decoder) decodeQuery(ev *QueryEvent, body []byte) error {
	postLen, err := d.postHeaderLength(QUERY_EVENT)
	if err != nil {
		return err
	}
	if postLen < 13 {
		return fmt.Errorf("%w: query post-header is %d, need at least 13",
			ErrPostHeaderTable, postLen)
	}
	if len(body) < postLen {
		return fmt.Errorf("%w: query post-header needs %d bytes", ErrTruncated, postLen)
	}
	c := &cursor{b: body}
	if ev.ThreadID, err = c.u32(); err != nil {
		return fmt.Errorf("%w: thread id: %v", ErrTruncated, err)
	}
	if ev.ExecutionTime, err = c.u32(); err != nil {
		return fmt.Errorf("%w: execution time: %v", ErrTruncated, err)
	}
	dbLen, err := c.u8()
	if err != nil {
		return fmt.Errorf("%w: database length: %v", ErrTruncated, err)
	}
	if ev.ErrorCode, err = c.u16(); err != nil {
		return fmt.Errorf("%w: error code: %v", ErrTruncated, err)
	}
	statusLen, err := c.u16()
	if err != nil {
		return fmt.Errorf("%w: status length: %v", ErrTruncated, err)
	}
	if err := c.skip(postLen - 13); err != nil {
		return fmt.Errorf("%w: query extra post-header: %v", ErrTruncated, err)
	}
	ev.StatusVars, err = c.take(int(statusLen))
	if err != nil {
		return fmt.Errorf("%w: status variables: %v", ErrTruncated, err)
	}
	db, err := c.take(int(dbLen))
	if err != nil {
		return fmt.Errorf("%w: database name: %v", ErrTruncated, err)
	}
	if b, err := c.u8(); err != nil {
		return fmt.Errorf("%w: database terminator: %v", ErrTruncated, err)
	} else if b != 0 {
		return fmt.Errorf("binlog: query database is not NUL terminated")
	}
	query, err := c.take(c.remaining())
	if err != nil {
		return fmt.Errorf("%w: query text: %v", ErrTruncated, err)
	}
	ev.Database = string(db)
	ev.Query = string(query)
	return nil
}

func (d *Decoder) decodeRotate(ev *RotateEvent, body []byte) error {
	postLen, err := d.postHeaderLength(ROTATE_EVENT)
	if err != nil {
		return err
	}
	if postLen < 8 || len(body) < postLen {
		return fmt.Errorf("%w: rotate post-header is %d, body is %d",
			ErrPostHeaderTable, postLen, len(body))
	}
	ev.Position = binary.LittleEndian.Uint64(body[:8])
	ev.NextLog = string(body[postLen:])
	return nil
}
