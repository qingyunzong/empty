package snmpv3

// SecurityModelUSM is the User-based Security Model defined by RFC 3414.
const SecurityModelUSM = 3

// MessageFlags is the one-octet msgFlags field from RFC 3412.
type MessageFlags byte

const (
	// FlagAuth indicates that the message is authenticated.
	FlagAuth MessageFlags = 0x01
	// FlagPrivacy indicates that the ScopedPDU is encrypted.
	FlagPrivacy MessageFlags = 0x02
	// FlagReportable indicates that a report may be returned.
	FlagReportable MessageFlags = 0x04
)

// Authenticated reports the authFlag bit.
func (f MessageFlags) Authenticated() bool { return f&FlagAuth != 0 }

// Private reports the privFlag bit.
func (f MessageFlags) Private() bool { return f&FlagPrivacy != 0 }

// Reportable reports the reportableFlag bit.
func (f MessageFlags) Reportable() bool { return f&FlagReportable != 0 }

// Valid reports whether only defined RFC 3412 flag bits are set.
func (f MessageFlags) Valid() bool { return f&^MessageFlags(0x07) == 0 }

// GlobalData contains msgID, msgMaxSize, msgFlags and msgSecurityModel.
type GlobalData struct {
	MessageID     int
	MaxSize       int
	Flags         MessageFlags
	SecurityModel int
}

// USMSecurityParameters is the decoded RFC 3414 UsmSecurityParameters sequence.
// Byte slices alias the original message buffer unless copied by the caller.
type USMSecurityParameters struct {
	EngineID          []byte
	EngineBoots       uint32
	EngineTime        uint32
	UserName          []byte
	AuthParameters    []byte
	PrivacyParameters []byte
}

// PDUType identifies an RFC 3416 PDU by its context-specific BER tag.
type PDUType byte

const (
	PDUGetRequest     PDUType = pduGetRequest
	PDUGetNextRequest PDUType = pduGetNextRequest
	PDUResponse       PDUType = pduResponse
	PDUSetRequest     PDUType = pduSetRequest
	PDUGetBulkRequest PDUType = pduGetBulkRequest
	PDUInformRequest  PDUType = pduInformRequest
	PDUTrapV2         PDUType = pduTrapV2
	PDUReport         PDUType = pduReport
)

// String returns the canonical SNMP PDU name.
func (t PDUType) String() string {
	switch t {
	case PDUGetRequest:
		return "GetRequest"
	case PDUGetNextRequest:
		return "GetNextRequest"
	case PDUResponse:
		return "Response"
	case PDUSetRequest:
		return "SetRequest"
	case PDUGetBulkRequest:
		return "GetBulkRequest"
	case PDUInformRequest:
		return "InformRequest"
	case PDUTrapV2:
		return "SNMPv2Trap"
	case PDUReport:
		return "Report"
	default:
		return "UnknownPDU"
	}
}

func (t PDUType) known() bool {
	switch t {
	case PDUGetRequest, PDUGetNextRequest, PDUResponse, PDUSetRequest,
		PDUGetBulkRequest, PDUInformRequest, PDUTrapV2, PDUReport:
		return true
	default:
		return false
	}
}

// PDU is the common SNMPv2 PDU structure. For GetBulkRequest,
// NonRepeaters and MaxRepetitions carry the second and third INTEGER fields;
// other PDU types use ErrorStatus and ErrorIndex.
type PDU struct {
	Type             PDUType
	RequestID        int64
	ErrorStatus      int64
	ErrorIndex       int64
	NonRepeaters     int64
	MaxRepetitions   int64
	VariableBindings []VarBind
}

// ScopedPDU contains the context identity and the encapsulated PDU.
type ScopedPDU struct {
	ContextEngineID []byte
	ContextName     []byte
	PDU             PDU
}

// Message is a decoded SNMPv3 message. A plaintext message has ScopedPDU set;
// a privacy-protected message exposes the encrypted OCTET STRING payload.
type Message struct {
	Version      int
	GlobalData   GlobalData
	USM          USMSecurityParameters
	ScopedPDU    *ScopedPDU
	Encrypted    bool
	EncryptedPDU []byte
}

// VarBind is one OBJECT IDENTIFIER/value pair.
type VarBind struct {
	Name  OID
	Value Value
}
