package boltcodec

const (
	ProtocolCodeBolt byte = 1

	ProtocolV1 byte = 1
	ProtocolV2 byte = 2

	TypeRequest  byte = 1
	TypeResponse byte = 2

	CRC32SwitchFlag byte = 0x01

	DefaultMaxFrameSize = 1 << 20
	MaximumFrameSize    = 4 << 20
)

const (
	v1RequestHeaderLength  = 20
	v1ResponseHeaderLength = 16
	v2RequestHeaderLength  = 22
	v2ResponseHeaderLength = 18
)

type Frame struct {
	Version        byte
	Type           byte
	CommandCode    uint16
	RequestID      uint32
	Timeout        uint32
	ResponseStatus uint16
	ProtocolSwitch byte
	HasCRC         bool
	CRC32          uint32

	ClassName []byte
	Header    []byte
	Content   []byte

	lengths frameLengths
}

func (f *Frame) setClassLength(v uint16)          { f.lengths.class = v }
func (f *Frame) setRequestHeaderLength(v uint16)  { f.lengths.header = v }
func (f *Frame) setResponseHeaderLength(v uint16) { f.lengths.header = v }
func (f *Frame) setContentLength(v uint32)        { f.lengths.content = v }

func (f Frame) classLengthValue() uint16          { return f.lengths.class }
func (f Frame) requestHeaderLengthValue() uint16  { return f.lengths.header }
func (f Frame) responseHeaderLengthValue() uint16 { return f.lengths.header }
func (f Frame) contentLengthValue() uint32        { return f.lengths.content }

// IsRequest reports whether the frame uses the request fixed-header layout.
func (f Frame) IsRequest() bool {
	return f.Type == TypeRequest
}

// IsResponse reports whether the frame uses the response fixed-header layout.
func (f Frame) IsResponse() bool {
	return f.Type == TypeResponse
}

// IsHeartbeat reports whether the frame carries a heartbeat command code.
func (f Frame) IsHeartbeat() bool {
	return f.CommandCode == CommandHeartbeatRequest || f.CommandCode == CommandHeartbeatResponse
}

// Clone returns an independent copy of the frame and its variable payloads.
func (f Frame) Clone() *Frame {
	clone := f
	clone.ClassName = cloneBytes(f.ClassName)
	clone.Header = cloneBytes(f.Header)
	clone.Content = cloneBytes(f.Content)
	return &clone
}

func cloneBytes(b []byte) []byte {
	if len(b) == 0 {
		return nil
	}
	c := make([]byte, len(b))
	copy(c, b)
	return c
}
