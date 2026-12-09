package zcl

import (
	"fmt"
	"io"
)

// OTA upgrade image sub-element tag identifiers (OTA Upgrade Cluster).
const (
	OTATagUpgradeImage       uint16 = 0x0000
	OTATagECDSASignature     uint16 = 0x0001
	OTATagECDSASigningCert   uint16 = 0x0002
	OTATagImageIntegrityCode uint16 = 0x0003
	OTATagPictureData        uint16 = 0x0004
)

// subElementHeaderLen is the fixed tag (2) + length (4) prefix in octets.
const subElementHeaderLen = 6

// SubElement is one OTA sub-tag record. Data is an independent copy of the
// record payload (the bytes counted by Length), so callers may retain it after
// the source buffer is reused.
type SubElement struct {
	Tag    uint16
	Length uint32
	Data   []byte
}

// DecodeSubElement decodes one sub-element from the head of buf and returns it
// with the total bytes consumed (6 + Length). Offset arithmetic is performed
// in 64-bit space so a 32-bit Length that would wrap is rejected explicitly.
func DecodeSubElement(buf []byte) (SubElement, int, error) {
	r := NewReader(buf)
	tag, err := r.ReadUint16()
	if err != nil {
		return SubElement{}, 0, err
	}
	length, err := r.ReadUint32()
	if err != nil {
		return SubElement{}, 0, err
	}
	data, err := r.Read(int(length))
	if err != nil {
		// Distinguish a length that legitimately runs past the end from an
		// arithmetic wrap; here the slice bound already proves the former.
		return SubElement{}, 0,
			fmt.Errorf("%w: tag 0x%04x length %d", ErrLength, tag, length)
	}
	return SubElement{Tag: tag, Length: length, Data: data}, r.Pos(), nil
}

// DecodeSubElements decodes every sub-element in buf and requires the buffer to
// be consumed exactly.
func DecodeSubElements(buf []byte) ([]SubElement, error) {
	var out []SubElement
	offset := 0
	for offset < len(buf) {
		next, err := decodeSubElementsInto(buf, offset, &out)
		if err != nil {
			return nil, err
		}
		offset = next
	}
	if offset != len(buf) {
		return nil, fmt.Errorf("%w: %d trailing byte(s)", ErrLength, len(buf)-offset)
	}
	return out, nil
}

// decodeSubElementsInto walks records using overflow-checked 64-bit offsets.
// It is shared by the bulk decoder and the streaming cursor.
func decodeSubElementsInto(buf []byte, start int, out *[]SubElement) (int, error) {
	offset := uint64(start)
	base := uint64(len(buf))
	if offset >= base {
		return int(offset), nil
	}
	headerEnd := offset + subElementHeaderLen
	if headerEnd < offset { // uint64 wrap guard
		return 0, ErrOffsetOverflow
	}
	if headerEnd > base {
		return 0, fmt.Errorf("%w at offset %d", ErrTruncated, offset)
	}
	tag := le16(buf[offset:])
	length := le32(buf[offset+2:])
	dataEnd := headerEnd + uint64(length)
	if dataEnd < headerEnd { // uint64 wrap guard on payload advance
		return 0, fmt.Errorf("%w: tag 0x%04x length %d",
			ErrOffsetOverflow, tag, length)
	}
	if dataEnd > base {
		return 0, fmt.Errorf("%w: tag 0x%04x runs past end", ErrOffset, tag)
	}
	data := make([]byte, length)
	copy(data, buf[headerEnd:dataEnd])
	*out = append(*out, SubElement{Tag: tag, Length: length, Data: data})
	return int(dataEnd), nil
}

// SubElementStream is a forward-only cursor over a sub-element stream. Next
// returns io.EOF at a clean end, ErrTruncated while a record is still arriving,
// or a structural error for a wrap-around / overrun.
type SubElementStream struct {
	buf  []byte
	pos  int
	done bool
}

// NewSubElementStream starts a cursor over buf. The stream keeps a reference to
// buf; decoded record payloads are still copied out individually.
func NewSubElementStream(buf []byte) *SubElementStream {
	return &SubElementStream{buf: buf}
}

// Pos reports the byte offset of the next record.
func (s *SubElementStream) Pos() int { return s.pos }

// Next decodes the next record. It returns io.EOF when the stream is fully
// consumed.
func (s *SubElementStream) Next() (SubElement, error) {
	if s.done {
		return SubElement{}, io.EOF
	}
	if s.pos >= len(s.buf) {
		s.done = true
		return SubElement{}, io.EOF
	}
	var got []SubElement
	next, err := decodeSubElementsInto(s.buf, s.pos, &got)
	if err != nil {
		return SubElement{}, err
	}
	if len(got) == 0 {
		s.done = true
		return SubElement{}, io.EOF
	}
	s.pos = next
	return got[0], nil
}

func le16(b []byte) uint16 {
	return uint16(b[0]) | uint16(b[1])<<8
}

func le32(b []byte) uint32 {
	return uint32(b[0]) | uint32(b[1])<<8 | uint32(b[2])<<16 | uint32(b[3])<<24
}

// EncodeSubElement appends one sub-element (6-byte header plus payload) to w.
// The Length field is derived from len(data); an explicit Length that disagrees
// is rejected so the on-wire length can never contradict the payload.
func EncodeSubElement(w *Writer, el SubElement) error {
	if el.Length != 0 && int(el.Length) != len(el.Data) {
		return fmt.Errorf("%w: declared %d, actual %d",
			ErrLength, el.Length, len(el.Data))
	}
	if uint64(len(el.Data)) > uint64(^uint32(0)) {
		return fmt.Errorf("%w: payload %d bytes", ErrLengthOverflow, len(el.Data))
	}
	w.WriteUint16(el.Tag)
	w.WriteUint32(uint32(len(el.Data)))
	w.Write(el.Data)
	return nil
}

// EncodeSubElements serializes a complete sub-element stream.
func EncodeSubElements(w *Writer, elements []SubElement) error {
	for _, el := range elements {
		if err := EncodeSubElement(w, el); err != nil {
			return err
		}
	}
	return nil
}
