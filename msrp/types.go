package msrp

import "strconv"

const (
	MaxSessionMemory = 16 << 20
	defaultMaxHeader = 64 << 10
	reserveMemory    = 128 << 10
	crlf             = "\r\n"
	hyphens          = "-------"
)

type Limits struct {
	MaxHeaderBytes  int
	MaxBodyBytes    int
	MaxSessionBytes int
	MaxBufferBytes  int
}

func DefaultLimits() Limits {
	return Limits{
		MaxHeaderBytes:  defaultMaxHeader,
		MaxBodyBytes:    MaxSessionMemory - reserveMemory,
		MaxSessionBytes: MaxSessionMemory,
		MaxBufferBytes:  MaxSessionMemory - defaultMaxHeader,
	}
}

type Header struct {
	Name  string
	Value string
}

type ByteRange struct {
	Start int
	End   int
	Total int
}

func (r ByteRange) String() string {
	return strconv.Itoa(r.Start) + "-" + strconv.Itoa(r.End) + "/" + strconv.Itoa(r.Total)
}

type Frame struct {
	TransactionID string
	Method        string
	Status        int
	Reason        string
	Headers       []Header
	ByteRange     *ByteRange
	Body          []byte
	EndFlag       byte
}

func (f *Frame) Header(name string) string {
	for _, header := range f.Headers {
		if equalFold(header.Name, name) {
			return header.Value
		}
	}
	return ""
}

func (f *Frame) MessageID() string {
	return f.Header("Message-ID")
}

func (f *Frame) IsComplete() bool {
	return f.EndFlag == '$'
}

func (f *Frame) IsAbort() bool {
	return f.EndFlag == '#'
}
