package twamp

// Wire sizes (octets) of every fixed TWAMP-Control message supported by this
// package.  The layouts follow RFC 5357 section 3 and the OWAMP-Control
// layouts of RFC 4656 section 3 that TWAMP inherits.
const (
	// ServerGreetingSize is the Server Greeting (RFC 5357 §3.1):
	// Unused[12] + Mode(4) + Challenge[16] + Salt[16] + Count(4) + MBZ(4).
	ServerGreetingSize = 56

	// ClientResponseSize is the Set-Up-Response / Client Response
	// (RFC 4656 §3.2): Unused[12] + Mode(4) + KeyID[80] + Token[64] +
	// Client-IV[16].
	ClientResponseSize = 176

	// ServerStartSize is the Server-Start / setup response
	// (RFC 4656 §3.3): MBZ[15] + Accept(1) + Server-IV[16] +
	// Start-Time(8) + MBZ[8].
	ServerStartSize = 48

	// RequestSessionSize is the TWAMP Request-TW-Session command
	// (RFC 5357 §3.5, RFC 4656 §3.5 without Schedule Slot Descriptions and
	// with a single HMAC): command word(4) + Type-P(4) + SID[16] +
	// Padding-Length(4) + Start-Time(8) + Timeout(8) +
	// Number-of-Schedule-Slots(4) + Number-of-Packets(4) + ports(4) +
	// Sender-Address[16] + Receiver-Address[16] + MBZ[8] + HMAC[16].
	RequestSessionSize = 112

	// AcceptSessionSize is the Accept-Session response (RFC 4656 §3.6):
	// Accept(1) + MBZ(1) + Port(2) + SID[16] + MBZ[12] + HMAC[16].
	AcceptSessionSize = 48

	// StartSessionsSize is the Start-Sessions command (RFC 4656 §3.7):
	// Command(1) + MBZ[3] + Number-of-Sessions(4) + MBZ[8] + HMAC[16].
	StartSessionsSize = 32

	// StopSessionsSize is the Stop-Sessions command (RFC 4656 §3.8) and has
	// the same layout as Start-Sessions with command number 3.
	StopSessionsSize = 32

	// MaxMessageSize is the largest fixed frame this package ever decodes.
	MaxMessageSize = ClientResponseSize

	// DefaultMaxBuffer is the default per-Decoder reassembly cache cap
	// (4 MiB).  A decoder never retains more than this many unparsed bytes.
	DefaultMaxBuffer = 4 << 20

	// minReadChunk bounds each io.Reader read performed by the streaming
	// decoder; it keeps cache growth predictable.
	minReadChunk = 4096
)

// TWAMP-Control command numbers from the IANA "TWAMP-Control Command Number"
// registry (RFC 5357 §3.4 and the IANA twamp-parameters registry).
const (
	CommandReserved0        byte = 0
	CommandForbidden1       byte = 1
	CommandStartSessions    byte = 2
	CommandStopSessions     byte = 3
	CommandReserved4        byte = 4
	CommandRequestTWSession byte = 5
	CommandExperimentation6 byte = 6
)

// Mode bits in the 32-bit big-endian Mode field.  The IANA TWAMP Modes
// registry assigns the numeric values 1, 2 and 4 to the three core modes;
// the field is interpreted as a big-endian uint32 bitmap whose low bits are
// the defined positions (RFC 4656 §3.1, RFC 5357 §3.1).
const (
	ModeUnauthenticated Mode = 1 << 0 // 0x00000001
	ModeAuthenticated   Mode = 1 << 1 // 0x00000002
	ModeEncrypted       Mode = 1 << 2 // 0x00000004

	// ModeCoreMask covers the three RFC 5357 core mode bits.
	ModeCoreMask Mode = ModeUnauthenticated | ModeAuthenticated | ModeEncrypted
)

// Accept codes shared by Server-Start and Accept-Session
// (RFC 4656 §3.3 "Values of the Accept Field").  Values 6..255 are reserved
// and a hardened platform decoder rejects them as abnormal status codes.
const (
	AcceptOK                          AcceptCode = 0
	AcceptFailure                     AcceptCode = 1
	AcceptInternalError               AcceptCode = 2
	AcceptNotSupported                AcceptCode = 3
	AcceptPermanentResourceLimitation AcceptCode = 4
	AcceptTemporaryResourceLimitation AcceptCode = 5
	// AcceptKnownMax is the largest defined accept code.
	AcceptKnownMax AcceptCode = 5
)

// Kind identifies a decoded TWAMP-Control message type.
type Kind uint8

const (
	KindUnknown Kind = iota
	KindServerGreeting
	KindClientResponse
	KindServerStart
	KindRequestSession
	KindAcceptSession
	KindStartSessions
	KindStopSessions
)

// String returns the canonical protocol name of the kind.
func (k Kind) String() string {
	switch k {
	case KindServerGreeting:
		return "ServerGreeting"
	case KindClientResponse:
		return "ClientResponse"
	case KindServerStart:
		return "ServerStart"
	case KindRequestSession:
		return "Request-TW-Session"
	case KindAcceptSession:
		return "Accept-Session"
	case KindStartSessions:
		return "Start-Sessions"
	case KindStopSessions:
		return "Stop-Sessions"
	default:
		return "Unknown"
	}
}

// Size returns the fixed wire size of the kind, or 0 for KindUnknown.
func (k Kind) Size() int {
	switch k {
	case KindServerGreeting:
		return ServerGreetingSize
	case KindClientResponse:
		return ClientResponseSize
	case KindServerStart:
		return ServerStartSize
	case KindRequestSession:
		return RequestSessionSize
	case KindAcceptSession:
		return AcceptSessionSize
	case KindStartSessions:
		return StartSessionsSize
	case KindStopSessions:
		return StopSessionsSize
	default:
		return 0
	}
}
