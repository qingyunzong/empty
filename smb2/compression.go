package smb2

const (
	compressionHeaderSize       = 12
	compressionChainedEntrySize = 8

	CompressionFlagChained uint16 = 0x0001

	CompressionNone     uint16 = 0x0000
	CompressionLznt     uint16 = 0x0001
	CompressionLz77     uint16 = 0x0002
	CompressionLz77Huff uint16 = 0x0003
)

var compressionProtocolID = [4]byte{0xfc, 0x53, 0x4d, 0x42}

func DecodeCompressionTransform(input []byte) (CompressionTransform, error) {
	if len(input) < compressionHeaderSize {
		return CompressionTransform{}, ErrTruncated
	}
	if input[0] != compressionProtocolID[0] || input[1] != compressionProtocolID[1] ||
		input[2] != compressionProtocolID[2] || input[3] != compressionProtocolID[3] {
		return CompressionTransform{}, ErrUnsupportedTransform
	}

	transform := CompressionTransform{
		OriginalCompressedSegmentSize: read32(input[4:]),
		CompressionAlgorithm:          read16(input[8:]),
		Flags:                         read16(input[10:]),
	}

	if transform.Flags&CompressionFlagChained != 0 {
		if len(input) < compressionHeaderSize+4 {
			return CompressionTransform{}, ErrTruncated
		}
		transform.Offset = read32(input[12:])
		entries, err := decodeChainedCompressionEntries(input[compressionHeaderSize+4:], transform.OriginalCompressedSegmentSize)
		if err != nil {
			return CompressionTransform{}, err
		}
		transform.ChainedEntries = entries
		return transform, nil
	}

	payloadStart := compressionHeaderSize
	if transform.Offset != 0 {
		if transform.Flags&CompressionFlagChained != 0 {
			return CompressionTransform{}, ErrInvalidCompression
		}
		if transform.Offset > uint32(len(input)-payloadStart) {
			return CompressionTransform{}, ErrLengthOverflow
		}
		payloadStart += int(transform.Offset)
	}
	payload := input[payloadStart:]
	if transform.CompressionAlgorithm == CompressionNone {
		if uint64(len(payload)) != uint64(transform.OriginalCompressedSegmentSize) {
			return CompressionTransform{}, ErrInvalidCompression
		}
		transform.UncompressedPayload = payload
	} else {
		if uint64(len(payload)) > uint64(transform.OriginalCompressedSegmentSize) {
			return CompressionTransform{}, ErrInvalidCompression
		}
		transform.CompressedPayload = payload
	}

	return transform, nil
}

func decodeChainedCompressionEntries(region []byte, totalOriginal uint32) ([]CompressionEntry, error) {
	entries := make([]CompressionEntry, 0, len(region)/(compressionChainedEntrySize+1))
	pos := 0
	originalSum := uint64(0)

	for pos < len(region) {
		if !fit(region, pos, compressionChainedEntrySize) {
			return nil, ErrTruncated
		}
		entry := CompressionEntry{
			OriginalSize:         read32(region[pos:]),
			CompressionAlgorithm: read16(region[pos+4:]),
			Flags:                read16(region[pos+6:]),
		}
		originalSum += uint64(entry.OriginalSize)
		if originalSum > uint64(totalOriginal) {
			return nil, ErrInvalidCompression
		}
		payloadStart := pos + compressionChainedEntrySize
		if entry.CompressionAlgorithm == CompressionNone {
			payloadEnd := uint64(payloadStart) + uint64(entry.OriginalSize)
			if payloadEnd > uint64(len(region)) {
				return nil, ErrLengthOverflow
			}
			entry.UncompressedPayload = region[payloadStart:payloadEnd]
			pos = int(payloadEnd)
			entries = append(entries, entry)
			if pos == len(region) {
				break
			}
			if entry.Flags&CompressionFlagChained == 0 {
				return nil, ErrInvalidCompression
			}
		} else {
			payload := region[payloadStart:]
			if uint64(len(payload)) > uint64(entry.OriginalSize) {
				return nil, ErrInvalidCompression
			}
			entry.CompressedPayload = payload
			entries = append(entries, entry)
			pos = len(region)
			break
		}
	}

	if originalSum != uint64(totalOriginal) {
		return nil, ErrInvalidCompression
	}
	return entries, nil
}

func MarshalCompressionTransform(transform CompressionTransform, buf []byte) ([]byte, error) {
	if transform.Flags&CompressionFlagChained == 0 &&
		len(transform.CompressedPayload) > 0 && len(transform.UncompressedPayload) > 0 {
		return nil, ErrInvalidCompression
	}

	need := uint64(compressionHeaderSize)
	if transform.Flags&CompressionFlagChained != 0 {
		need += 4
		for range transform.ChainedEntries {
			need += compressionChainedEntrySize
		}
		totalOriginal := uint64(0)
		for _, entry := range transform.ChainedEntries {
			if len(entry.CompressedPayload) > 0 && len(entry.UncompressedPayload) > 0 {
				return nil, ErrInvalidCompression
			}
			totalOriginal += uint64(entry.OriginalSize)
			need += uint64(len(entry.CompressedPayload)) + uint64(len(entry.UncompressedPayload))
		}
		if transform.Flags&CompressionFlagChained != 0 && totalOriginal != uint64(transform.OriginalCompressedSegmentSize) {
			return nil, ErrInvalidCompression
		}
		if need > uint64(maxInt) {
			return nil, ErrLengthOverflow
		}
	} else {
		need += uint64(transform.Offset) + uint64(len(transform.CompressedPayload)) + uint64(len(transform.UncompressedPayload))
		if need > uint64(maxInt) {
			return nil, ErrLengthOverflow
		}
	}
	needInt := int(need)

	if cap(buf) < needInt {
		buf = make([]byte, 0, needInt)
	} else {
		buf = buf[:0]
	}

	buf = append(buf, compressionProtocolID[:]...)
	buf = appendUint32(buf, transform.OriginalCompressedSegmentSize)
	buf = appendUint16(buf, transform.CompressionAlgorithm)
	buf = appendUint16(buf, transform.Flags)

	if transform.Flags&CompressionFlagChained != 0 {
		buf = appendUint32(buf, transform.Offset)
		for index, entry := range transform.ChainedEntries {
			buf = appendUint32(buf, entry.OriginalSize)
			buf = appendUint16(buf, entry.CompressionAlgorithm)
			flags := entry.Flags
			if index != len(transform.ChainedEntries)-1 {
				flags |= CompressionFlagChained
			}
			buf = appendUint16(buf, flags)
			buf = append(buf, entry.CompressedPayload...)
			buf = append(buf, entry.UncompressedPayload...)
		}
		return buf, nil
	}

	if transform.Offset > 0 {
		buf = append(buf, make([]byte, int(transform.Offset))...)
	}
	buf = append(buf, transform.CompressedPayload...)
	buf = append(buf, transform.UncompressedPayload...)
	return buf, nil
}
