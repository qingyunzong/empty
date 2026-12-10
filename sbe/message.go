package sbe

// Header is the standard 8-byte SBE message header. All fields are little
// endian on the wire.
type Header struct {
	BlockLength uint16
	TemplateID  uint16
	SchemaID    uint16
	Version     uint16
}

// ReadHeader decodes an SBE message header from the beginning of buf.
func ReadHeader(buf []byte) (Header, error) {
	if len(buf) < HeaderSize {
		return Header{}, violation(ErrTruncated, CodeHeader, len(buf), "need %d header bytes, have %d", HeaderSize, len(buf))
	}
	return Header{
		BlockLength: readUint16(buf[0:2]),
		TemplateID:  readUint16(buf[2:4]),
		SchemaID:    readUint16(buf[4:6]),
		Version:     readUint16(buf[6:8]),
	}, nil
}

func writeHeader(dst []byte, h Header) {
	putUint16(dst[0:2], h.BlockLength)
	putUint16(dst[2:4], h.TemplateID)
	putUint16(dst[4:6], h.SchemaID)
	putUint16(dst[6:8], h.Version)
}
