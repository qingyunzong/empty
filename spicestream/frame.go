package spicestream

type Header struct {
	Format        Format
	Serial        uint64
	Type          uint16
	Size          uint32
	SubListOffset uint32
}

type Frame struct {
	Header
	Body    []byte
	SubList *SubList
}

func (f *Frame) MainBody() []byte {
	if f == nil {
		return nil
	}
	if f.Format == FormatFull && f.SubListOffset != 0 && int(f.SubListOffset) <= len(f.Body) {
		return f.Body[:f.SubListOffset]
	}
	return f.Body
}

func (f *Frame) WireSize() int {
	if f == nil {
		return 0
	}
	return f.Format.HeaderSize() + len(f.Body)
}
