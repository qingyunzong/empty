package sigcodec

// Protocol identifies the text signaling grammar used by a frame.
type Protocol uint8

const (
	// ProtocolAuto lets the decoder identify MGCP or Megaco from the first line.
	ProtocolAuto Protocol = iota
	// ProtocolMGCP is RFC 3435 MGCP 1.0 text framing.
	ProtocolMGCP
	// ProtocolMegaco is RFC 3525/H.248.1 text encoding referenced by RFC 5125.
	ProtocolMegaco
)

// String returns the stable protocol name.
func (p Protocol) String() string {
	switch p {
	case ProtocolMGCP:
		return "mgcp"
	case ProtocolMegaco:
		return "megaco"
	default:
		return "auto"
	}
}

// Direction distinguishes transaction requests from responses/replies.
type Direction uint8

const (
	DirectionUnknown Direction = iota
	DirectionRequest
	DirectionResponse
)

// String returns the stable direction name.
func (d Direction) String() string {
	switch d {
	case DirectionRequest:
		return "request"
	case DirectionResponse:
		return "response"
	default:
		return "unknown"
	}
}

// Parameter is one colon-delimited MGCP parameter line.
type Parameter struct {
	// Name is the parameter name before the first colon.
	Name string
	// Value is the trimmed parameter value after the first colon.
	Value string
	// Line is the one-based physical line number in Frame.Raw.
	Line int
}

// Transaction identifies a transaction number found in a frame.
type Transaction struct {
	// ID is the validated unsigned 32-bit transaction identifier.
	ID uint32
	// Line is the one-based physical line containing the identifier.
	Line int
	// Offset is the zero-based offset of the decimal identifier in Frame.Raw.
	Offset int
	// Keyword is the contextual keyword such as "Transaction" or "Reply".
	Keyword string
}

// Frame is one complete decoded MGCP or Megaco/H.248 wire message.
//
// Raw always contains the exact bytes consumed from the stream for this frame,
// including its line ending. Parsed string fields are views copied into Go
// strings, so Frame remains safe to retain after the Decoder advances.
type Frame struct {
	// Protocol is the detected grammar.
	Protocol Protocol
	// Direction is request or response when the grammar identifies it.
	Direction Direction
	// TransactionID is the primary validated transaction identifier.
	TransactionID uint32
	// HasTransactionID reports whether a contextual transaction number was found.
	HasTransactionID bool
	// Transactions contains every contextually recognized transaction number.
	Transactions []Transaction

	// Code is the MGCP three-digit response code, or zero for requests.
	Code int
	// Command is the MGCP verb (CRCX, MDCX, ...) or Megaco top-level keyword.
	Command string
	// Version is the protocol version token, for example MGCP/1.0 or MEGACO/1.
	Version string
	// Endpoint is the MGCP endpoint identifier from the request line.
	Endpoint string
	// Reason is the optional free-text MGCP response string.
	Reason string

	// Parameters contains validated MGCP colon parameters in wire order.
	Parameters []Parameter
	// Body contains bytes after the MGCP blank-line separator (usually SDP).
	Body []byte

	// Raw is the exact complete frame bytes from the TCP byte stream.
	Raw []byte
}

// TransactionIDs returns all validated transaction identifiers in wire order.
func (f *Frame) TransactionIDs() []uint32 {
	if f == nil || len(f.Transactions) == 0 {
		return nil
	}
	ids := make([]uint32, 0, len(f.Transactions))
	for _, transaction := range f.Transactions {
		ids = append(ids, transaction.ID)
	}
	return ids
}
