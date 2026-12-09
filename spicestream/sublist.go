package spicestream

import (
	"encoding/binary"
	"sort"
)

type SubList struct {
	Offset  uint32
	Count   uint16
	Offsets []uint32
}

type SubMessage struct {
	Index  int
	Offset uint32
	Type   uint16
	Size   uint32
	Body   []byte
}

type byteSpan struct {
	start uint64
	end   uint64
	index int
}

func DecodeSubList(body []byte, offset uint32) (*SubList, error) {
	bodyLength := uint64(len(body))
	listStart := uint64(offset)
	if listStart+SubListCountSize > bodyLength {
		return nil, frameBoundsError("decode SpiceSubMessageList count", listStart, bodyLength, 0,
			ErrSubList)
	}

	count := binary.LittleEndian.Uint16(body[offset : offset+SubListCountSize])
	arrayStart := listStart + SubListCountSize
	arrayLength := uint64(count) * 4
	listEnd := arrayStart + arrayLength
	if listEnd > bodyLength {
		return nil, frameBoundsError("decode SpiceSubMessageList offset array", arrayStart, listEnd, bodyLength,
			ErrSubList)
	}

	offsets := make([]uint32, count)
	for i := range offsets {
		field := int(arrayStart) + i*4
		offsets[i] = binary.LittleEndian.Uint32(body[field : field+4])
	}

	spans := make([]byteSpan, 0, count)
	for i, messageOffset := range offsets {
		start := uint64(messageOffset)
		if start+SubMessageHeaderSize > bodyLength {
			return nil, frameBoundsError("decode SpiceSubMessage header", start, SubMessageHeaderSize, bodyLength,
				ErrSubList)
		}

		messageSize := binary.LittleEndian.Uint32(body[messageOffset+2 : messageOffset+6])
		end := start + SubMessageHeaderSize + uint64(messageSize)
		if end > bodyLength {
			return nil, frameBoundsError("decode SpiceSubMessage body", start, end, bodyLength,
				ErrSubList)
		}

		if spansOverlap(listStart, listEnd, start, end) {
			return nil, frameBoundsError("sub-message aliases SpiceSubMessageList", start, end, listEnd,
				ErrSubListCycle)
		}
		spans = append(spans, byteSpan{start: start, end: end, index: i})
	}

	sort.Slice(spans, func(i, j int) bool {
		return spans[i].start < spans[j].start
	})

	var maximumEnd uint64
	for _, span := range spans {
		if span.start < maximumEnd {
			return nil, frameBoundsError("overlapping sub-message offsets", span.start, span.end, maximumEnd,
				ErrSubListCycle)
		}
		if span.end > maximumEnd {
			maximumEnd = span.end
		}
	}

	return &SubList{Offset: offset, Count: count, Offsets: offsets}, nil
}

func (l *SubList) Message(body []byte, index int) (SubMessage, error) {
	if l == nil || index < 0 || index >= len(l.Offsets) {
		return SubMessage{}, frameError("select SpiceSubMessage", ErrInvalidArgument)
	}

	offset := l.Offsets[index]
	if uint64(offset)+SubMessageHeaderSize > uint64(len(body)) {
		return SubMessage{}, frameBoundsError("select SpiceSubMessage header", uint64(offset),
			SubMessageHeaderSize, uint64(len(body)), ErrSubList)
	}

	messageType := binary.LittleEndian.Uint16(body[offset : offset+2])
	messageSize := binary.LittleEndian.Uint32(body[offset+2 : offset+6])
	start := int(offset) + SubMessageHeaderSize
	end := start + int(messageSize)
	if end > len(body) {
		return SubMessage{}, frameBoundsError("select SpiceSubMessage body", uint64(offset),
			uint64(end), uint64(len(body)), ErrSubList)
	}

	return SubMessage{
		Index:  index,
		Offset: offset,
		Type:   messageType,
		Size:   messageSize,
		Body:   body[start:end],
	}, nil
}

func spansOverlap(startA, endA, startB, endB uint64) bool {
	return startA < endB && startB < endA
}
