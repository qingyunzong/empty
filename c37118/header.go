package c37118

// HeaderFrame carries free-form, human-readable (ASCII) information sent by
// the PMU/PDC.
type HeaderFrame struct {
	Header
	Data []byte
}

func (h *HeaderFrame) Type() FrameType { return FrameHeader }

func (h *HeaderFrame) MarshalBinary() ([]byte, error) {
	return marshalFrame(FrameHeader, &h.Header, h.Data)
}
