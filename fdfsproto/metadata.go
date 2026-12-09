package fdfsproto

import (
	"bytes"
	"errors"
	"fmt"
	"strings"
)

// MetaData wire separators: records are "key 0x01 value 0x02" repeated.
const (
	MetaFieldSep  = 0x01
	MetaRecordSep = 0x02
)

var (
	ErrMetaEmptyKey  = errors.New("fdfsproto: metadata key is empty")
	ErrMetaDelimiter = errors.New("fdfsproto: metadata contains raw separator byte")
	ErrMetaTruncated = errors.New("fdfsproto: metadata stream truncated or missing separator")
)

// checkMetaToken rejects keys/values carrying either raw separator; such
// bytes would let a peer reshape the record boundaries seen downstream.
func checkMetaToken(kind, s string) error {
	if strings.IndexByte(s, MetaFieldSep) >= 0 || strings.IndexByte(s, MetaRecordSep) >= 0 {
		return fmt.Errorf("%w in %s", ErrMetaDelimiter, kind)
	}
	return nil
}

// MetaDataBuilder incrementally encodes a MetaData stream. It is not safe
// for concurrent use; reuse it across frames with Reset.
type MetaDataBuilder struct {
	buf []byte
}

// Add appends one key/value record. The key must be non-empty and neither
// key nor value may contain MetaFieldSep or MetaRecordSep.
func (b *MetaDataBuilder) Add(key, value string) error {
	if key == "" {
		return ErrMetaEmptyKey
	}
	if err := checkMetaToken("key", key); err != nil {
		return err
	}
	if err := checkMetaToken("value", value); err != nil {
		return err
	}
	b.buf = append(b.buf, key...)
	b.buf = append(b.buf, MetaFieldSep)
	b.buf = append(b.buf, value...)
	b.buf = append(b.buf, MetaRecordSep)
	return nil
}

// Bytes returns the encoded stream. It aliases the builder's storage and is
// invalidated by the next Add or Reset.
func (b *MetaDataBuilder) Bytes() []byte { return b.buf }

// Len returns the encoded length in bytes.
func (b *MetaDataBuilder) Len() int { return len(b.buf) }

// Reset clears the builder for reuse, keeping the underlying capacity.
func (b *MetaDataBuilder) Reset() { b.buf = b.buf[:0] }

// ParseMetaData strictly scans a MetaData stream, invoking yield for every
// key/value pair. The key/value slices alias data and are valid only during
// the callback; yield may return false to stop iteration early.
//
// The grammar is enforced exactly: every record must be
// "key 0x01 value 0x02", keys must be non-empty, and neither token may
// contain the opposite separator. A stream that ends mid-record, carries a
// swapped/duplicated separator, or hides a separator inside a token is
// rejected instead of being reinterpreted.
func ParseMetaData(data []byte, yield func(key, value []byte) bool) error {
	for len(data) > 0 {
		i := bytes.IndexByte(data, MetaFieldSep)
		if i < 0 {
			return fmt.Errorf("%w: record without field separator", ErrMetaTruncated)
		}
		key := data[:i]
		if len(key) == 0 {
			return ErrMetaEmptyKey
		}
		if bytes.IndexByte(key, MetaRecordSep) >= 0 {
			return fmt.Errorf("%w in key", ErrMetaDelimiter)
		}
		rest := data[i+1:]
		j := bytes.IndexByte(rest, MetaRecordSep)
		if j < 0 {
			return fmt.Errorf("%w: record without record separator", ErrMetaTruncated)
		}
		value := rest[:j]
		if bytes.IndexByte(value, MetaFieldSep) >= 0 {
			return fmt.Errorf("%w in value", ErrMetaDelimiter)
		}
		if !yield(key, value) {
			return nil
		}
		data = rest[j+1:]
	}
	return nil
}
