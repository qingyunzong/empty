package chblock

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
)

type decoder struct {
	cfg    Config
	bud    *budget
	q      *byteReader
	format Format
}

func newDecoder(r io.Reader, cfg Config, format Format) (*decoder, error) {
	bud := newBudget(cfg.MemoryBudget)
	q, err := newByteReader(r, cfg, bud)
	if err != nil {
		return nil, err
	}
	return &decoder{cfg: cfg, bud: bud, q: q, format: format}, nil
}

func (d *decoder) fail(code Code, sentinel error, stage string, format string, args ...any) error {
	message := fmt.Sprintf(format, args...)
	return &ProtocolError{
		Code:    code,
		Format:  d.format,
		Stage:   stage,
		Offset:  d.q.offset,
		Message: message,
		Err:     sentinel,
	}
}

func (d *decoder) varUInt(stage string) (uint64, error) {
	var value uint64
	for i := 0; i < MaxVarUIntBytes; i++ {
		b, err := d.q.ReadByte()
		if err != nil {
			return 0, d.fail(CodeTruncated, ErrTruncated, stage, "reading VarUInt: %v", err)
		}
		payload := uint64(b & 0x7f)
		if i == MaxVarUIntBytes-1 {
			if b&0x80 != 0 {
				return 0, d.fail(CodeVarUIntTooLong, ErrVarUIntTooLong, stage, "VarUInt has a continuation bit in its tenth byte; encoding exceeds uint64")
			}
			if payload > 1 {
				return 0, d.fail(CodeVarUIntOverflow, ErrVarUIntOverflow, stage, "tenth VarUInt payload %#x shifts beyond uint64", payload)
			}
			if d.cfg.StrictCanonicalVarUInt && payload == 0 {
				return 0, d.fail(CodeVarUInt, ErrVarUInt, stage, "non-minimal ten-byte VarUInt encoding")
			}
			value |= payload << 63
			return value, nil
		}
		if b&0x80 == 0 {
			if d.cfg.StrictCanonicalVarUInt && i > 0 && payload == 0 {
				return 0, d.fail(CodeVarUInt, ErrVarUInt, stage, "non-minimal VarUInt encoding at byte %d", i+1)
			}
			value |= payload << (7 * i)
			return value, nil
		}
		value |= payload << (7 * i)
	}
	return 0, d.fail(CodeVarUIntTooLong, ErrVarUIntTooLong, stage, "VarUInt exceeds ten bytes")
}

func (d *decoder) fixedUint(width int, stage string) (uint64, error) {
	if width < 1 || width > 8 {
		return 0, d.fail(CodeInvalidConfig, ErrInvalidConfig, stage, "unsupported fixed width %d", width)
	}
	var buf [8]byte
	if err := d.q.readFull(buf[:width]); err != nil {
		return 0, d.fail(CodeTruncated, ErrTruncated, stage, "reading %d-byte integer: %v", width, err)
	}
	return readUintLE(buf[:width]), nil
}

func (d *decoder) readBytes(n uint64, stage string) ([]byte, error) {
	if n > uint64(math.MaxInt) {
		return nil, d.fail(CodeBudget, ErrBudgetExceeded, stage, "declared byte length %d exceeds address space", n)
	}
	if err := d.bud.charge(int64(n)); err != nil {
		return nil, d.fail(CodeBudget, err, stage, "allocating %d bytes exceeds memory budget", n)
	}
	buf := make([]byte, int(n))
	if err := d.q.readFull(buf); err != nil {
		return nil, d.fail(CodeTruncated, ErrTruncated, stage, "reading %d bytes: %v", n, err)
	}
	return buf, nil
}

func (d *decoder) boundedString(limit int64, stage string) (string, error) {
	n, err := d.varUInt(stage + " length")
	if err != nil {
		return "", err
	}
	if limit < 0 || n > uint64(limit) {
		code := CodeStringTooLarge
		sentinel := ErrStringTooLarge
		if stage == "column name" {
			code = CodeNameTooLarge
			sentinel = ErrNameTooLarge
		} else if stage == "column type" {
			code = CodeTypeTooLarge
			sentinel = ErrTypeTooLarge
		}
		return "", d.fail(code, sentinel, stage, "length %d exceeds limit %d", n, limit)
	}
	buf, err := d.readBytes(n, stage)
	if err != nil {
		return "", err
	}
	return string(buf), nil
}

func (d *decoder) boolByte(stage string) (bool, error) {
	b, err := d.q.ReadByte()
	if err != nil {
		return false, d.fail(CodeTruncated, ErrTruncated, stage, "reading boolean: %v", err)
	}
	return b != 0, nil
}

func (d *decoder) blockInfo() (BlockInfo, error) {
	info := BlockInfo{Present: true}
	for fields := 0; ; fields++ {
		id, err := d.varUInt("BlockInfo field id")
		if err != nil {
			return info, err
		}
		if id == 0 {
			break
		}
		if fields >= d.cfg.MaxBlockInfoFields {
			return info, d.fail(CodeTooManyFields, ErrTooManyFields, "BlockInfo", "more than %d fields", d.cfg.MaxBlockInfoFields)
		}
		switch id {
		case 1:
			overflows, err := d.boolByte("BlockInfo is_overflows")
			if err != nil {
				return info, err
			}
			info.Overflows = overflows
		case 2:
			bucket, err := d.fixedUint(4, "BlockInfo bucket_num")
			if err != nil {
				return info, err
			}
			info.Bucket = int32(bucket)
		case 3:
			count, err := d.varUInt("BlockInfo out_of_order_buckets count")
			if err != nil {
				return info, err
			}
			if count > d.cfg.MaxArrayElements || count > uint64(math.MaxInt64)/4 {
				return info, d.fail(CodeArrayCount, ErrArrayCount, "BlockInfo", "out-of-order bucket count %d exceeds limit", count)
			}
			raw, err := d.readBytes(count*4, "BlockInfo out_of_order_buckets")
			if err != nil {
				return info, err
			}
			buckets := make([]int32, count)
			for i := range buckets {
				buckets[i] = int32(binary.LittleEndian.Uint32(raw[i*4:]))
			}
			info.OutOfOrderBuckets = buckets
		default:
			return info, d.fail(CodeBlockInfo, ErrBlockInfo, "BlockInfo", "unknown field id %d; gateway rejects non-self-describing prefix", id)
		}
	}
	return info, nil
}

func annotateColumn(err error, name, format string) error {
	if err == nil {
		return nil
	}
	var pe *ProtocolError
	if errors.As(err, &pe) {
		if pe.Column == "" {
			pe.Column = name
		}
		if pe.Format == "" {
			pe.Format = Format(format)
		}
		return pe
	}
	return &ProtocolError{Code: CodeTruncated, Format: Format(format), Column: name, Err: err, Message: err.Error()}
}
