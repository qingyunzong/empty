package natswire

// Op identifies a NATS wire operation.
type Op uint8

const (
	OpUnknown Op = iota
	OpConnect
	OpInfo
	OpPub
	OpHPub
	OpSub
	OpUnsub
	OpMsg
	OpHMsg
	OpPing
	OpPong
	OpErr
	OpOK
)

// String returns the canonical wire spelling of the operation.
func (o Op) String() string {
	switch o {
	case OpConnect:
		return "CONNECT"
	case OpInfo:
		return "INFO"
	case OpPub:
		return "PUB"
	case OpHPub:
		return "HPUB"
	case OpSub:
		return "SUB"
	case OpUnsub:
		return "UNSUB"
	case OpMsg:
		return "MSG"
	case OpHMsg:
		return "HMSG"
	case OpPing:
		return "PING"
	case OpPong:
		return "PONG"
	case OpErr:
		return "-ERR"
	case OpOK:
		return "+OK"
	default:
		return "UNKNOWN"
	}
}

// Message is the decoded representation of one NATS protocol frame.
//
// JSON, Data and Header alias bytes owned by the Decoder. They remain valid
// until the next call to Feed or Reset on the producing Decoder; callers
// that retain a frame beyond that boundary must use Clone. String fields
// (Subject, Reply, SID) are copied and always safe to keep.
type Message struct {
	Op      Op
	Subject string
	Reply   string
	SID     string
	// JSON holds the argument of CONNECT/INFO, including surrounding
	// whitespace as transmitted.
	JSON []byte
	// Data is the full payload of PUB/HPUB/MSG/HMSG.
	Data []byte
	// Header is the NATS headers block (length HeaderLen) of HPUB/HMSG;
	// Body is the remaining payload after the header block.
	Header []byte
	Body   []byte
	// HeaderLen and TotalLen carry the declared lengths verbatim.
	HeaderLen int
	TotalLen  int
	// MaxMsgs is the optional limit of UNSUB; HasMax distinguishes the
	// two- and three-token forms.
	MaxMsgs int
	HasMax  bool
	// ErrText is the single-quoted reason string of an -ERR frame.
	ErrText string
}

// Clone returns a deep copy whose byte slices are independent of the
// Decoder buffer.
func (m *Message) Clone() *Message {
	cp := *m
	if m.JSON != nil {
		cp.JSON = append([]byte(nil), m.JSON...)
	}
	if m.Data != nil {
		cp.Data = append([]byte(nil), m.Data...)
	}
	if m.Header != nil {
		cp.Header = append([]byte(nil), m.Header...)
	}
	if m.Body != nil {
		cp.Body = append([]byte(nil), m.Body...)
	}
	return &cp
}

// Config bounds a Decoder. The zero value is replaced by DefaultConfig.
type Config struct {
	// MaxControlLine is the maximum number of bytes in a control line
	// including its terminating CRLF.
	MaxControlLine int
	// MaxPayload rejects PUB/HPUB/MSG/HMSG frames whose declared total
	// payload length exceeds this value, before buffering the body.
	MaxPayload int
	// MaxBuffer is the hard upper bound on bytes retained per connection
	// while waiting for an incomplete frame. It also bounds the largest
	// frame that can ever be decoded.
	MaxBuffer int
}

const (
	// DefaultMaxControlLine mirrors the NATS reference server default.
	DefaultMaxControlLine = 4096
	// DefaultMaxPayload is four megabytes.
	DefaultMaxPayload = 4 * 1024 * 1024
	// DefaultMaxBuffer caps per-connection buffering at four megabytes.
	DefaultMaxBuffer = 4 * 1024 * 1024
)

// DefaultConfig returns the recommended limits: 4 KiB control lines,
// 4 MiB payloads and 4 MiB per-connection buffer.
func DefaultConfig() Config {
	return Config{
		MaxControlLine: DefaultMaxControlLine,
		MaxPayload:     DefaultMaxPayload,
		MaxBuffer:      DefaultMaxBuffer,
	}
}

func (c *Config) normalize() error {
	if c.MaxControlLine == 0 {
		c.MaxControlLine = DefaultMaxControlLine
	}
	if c.MaxPayload == 0 {
		c.MaxPayload = DefaultMaxPayload
	}
	if c.MaxBuffer == 0 {
		c.MaxBuffer = DefaultMaxBuffer
	}
	if c.MaxControlLine < 0 || c.MaxPayload < 0 || c.MaxBuffer < 0 {
		return ErrMalformed
	}
	if c.MaxControlLine > c.MaxBuffer {
		return ErrBufferLimit
	}
	if c.MaxPayload > c.MaxBuffer {
		// The hard buffer cap always wins.
		c.MaxPayload = c.MaxBuffer
	}
	return nil
}

// isValidSubject enforces the NATS subject grammar: one or more non-empty
// dot-separated tokens made of printable non-space bytes. Tabs, CR, LF and
// other control bytes are rejected.
func isValidSubject(subject []byte) bool {
	if len(subject) == 0 {
		return false
	}
	tokenStart := 0
	for i, b := range subject {
		switch {
		case b == '.':
			if i == tokenStart {
				return false // empty token: leading or repeated dot
			}
			tokenStart = i + 1
		case b <= 0x20 || b == 0x7f:
			return false // whitespace or control byte
		}
	}
	return tokenStart < len(subject) // no trailing dot / empty final token
}

// isValidSubSubject additionally allows SUB wildcards: a standalone '*'
// token anywhere, or a standalone '>' only as the final token.
func isValidSubSubject(subject []byte) bool {
	if len(subject) == 0 {
		return false
	}
	tokenStart := 0
	for i := 0; i <= len(subject); i++ {
		if i != len(subject) && subject[i] != '.' {
			continue
		}
		token := subject[tokenStart:i]
		if len(token) == 0 {
			return false
		}
		for _, b := range token {
			if b <= 0x20 || b == 0x7f {
				return false
			}
		}
		for _, b := range token {
			if b == '*' || b == '>' {
				if len(token) != 1 {
					return false // wildcard must occupy the whole token
				}
				if b == '>' && i != len(subject) {
					return false // '>' may only be the final token
				}
			}
		}
		tokenStart = i + 1
	}
	return true
}

// hasWildcard reports whether a validated subject contains a wildcard token.
func hasWildcard(subject []byte) bool {
	for i := 0; i < len(subject); i++ {
		if subject[i] != '*' && subject[i] != '>' {
			continue
		}
		ok := (i == 0 || subject[i-1] == '.') &&
			(i == len(subject)-1 || subject[i+1] == '.')
		if ok {
			return true
		}
	}
	return false
}

// isPrintableToken accepts the grammar for SID/queue/verb arguments:
// non-empty, no spaces and no control bytes.
func isPrintableToken(token []byte) bool {
	if len(token) == 0 {
		return false
	}
	for _, b := range token {
		if b <= 0x20 || b == 0x7f {
			return false
		}
	}
	return true
}

// isReasonText validates the body of a single-quoted -ERR reason: spaces
// and printable punctuation are allowed, but control bytes and embedded
// quotes are not.
func isReasonText(text []byte) bool {
	for _, b := range text {
		if b == '\'' || b == '\r' || b == '\n' || b == 0 || b == 0x7f {
			return false
		}
	}
	return true
}

// identifyOp maps a leading verb to its Op. The returned length is the
// verb width in bytes.
func identifyOp(line []byte) (Op, int) {
	switch {
	case len(line) >= 7 && string(line[:7]) == "CONNECT" && verbEnd(line, 7):
		return OpConnect, 7
	case len(line) >= 4 && string(line[:4]) == "INFO" && verbEnd(line, 4):
		return OpInfo, 4
	case len(line) >= 4 && string(line[:4]) == "HPUB" && verbEnd(line, 4):
		return OpHPub, 4
	case len(line) >= 4 && string(line[:4]) == "HMSG" && verbEnd(line, 4):
		return OpHMsg, 4
	case len(line) >= 3 && string(line[:3]) == "PUB" && verbEnd(line, 3):
		return OpPub, 3
	case len(line) >= 3 && string(line[:3]) == "SUB" && verbEnd(line, 3):
		return OpSub, 3
	case len(line) >= 5 && string(line[:5]) == "UNSUB" && verbEnd(line, 5):
		return OpUnsub, 5
	case len(line) >= 3 && string(line[:3]) == "MSG" && verbEnd(line, 3):
		return OpMsg, 3
	case len(line) >= 4 && string(line[:4]) == "PING" && verbEnd(line, 4):
		return OpPing, 4
	case len(line) >= 4 && string(line[:4]) == "PONG" && verbEnd(line, 4):
		return OpPong, 4
	case len(line) >= 4 && string(line[:4]) == "-ERR" && verbEnd(line, 4):
		return OpErr, 4
	case len(line) >= 3 && string(line[:3]) == "+OK" && verbEnd(line, 3):
		return OpOK, 3
	default:
		return OpUnknown, 0
	}
}

// verbEnd ensures a verb is a whole word: the line is exactly the verb or
// continues with a single argument space. Prefixes such as "PUBLIC" fail.
func verbEnd(line []byte, width int) bool {
	return len(line) == width || line[width] == ' '
}
