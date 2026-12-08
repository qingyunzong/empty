package smb2

const (
	ProtocolSMB2 = 0x424D53FE

	HeaderSize       = 64
	ContextAlignment = 8
)

const (
	FlagServerSideRedir uint32 = 0x00000001
	FlagAsyncCommand    uint32 = 0x00000002
	FlagRelatedOps      uint32 = 0x00000004
	FlagSigned          uint32 = 0x00000008
	FlagDFS             uint32 = 0x10000000
	FlagReplayOperation uint32 = 0x20000000
)

const (
	DirectionRequest Direction = iota
	DirectionResponse
)

type Direction uint8

type Frame struct {
	Commands []Command
}

type Command struct {
	CreditCharge      uint16
	ChannelSequence   uint16
	Status            uint32
	Command           uint16
	Credits           uint16
	Flags             uint32
	NextCommand       uint32
	MessageID         uint64
	AsyncID           uint32
	TreeID            uint32
	SessionID         uint64
	Direction         Direction
	Payload           []byte
	NegotiateRequest  *NegotiateRequest
	NegotiateResponse *NegotiateResponse
	SessionRequest    *SessionSetupRequest
	SessionResponse   *SessionSetupResponse
	CreateRequest     *CreateRequest
	CreateResponse    *CreateResponse
}

type NegotiateRequest struct {
	DialectRevision      uint16
	SecurityMode         uint16
	Capabilities         uint32
	ClientGUID           []byte
	Dialects             []uint16
	DialectData          []byte
	NegotiateContextData []byte
	Contexts             []NegotiateContext
}

type NegotiateResponse struct {
	SecurityMode          uint16
	DialectRevision       uint16
	NegotiateContextCount uint16
	ServerGUID            []byte
	Capabilities          uint32
	MaxTransactSize       uint32
	MaxReadSize           uint32
	MaxWriteSize          uint32
	SystemTime            uint64
	ServerStartTime       uint64
	SecurityBlob          []byte
	NegotiateContextData  []byte
	Contexts              []NegotiateContext
}

type SessionSetupRequest struct {
	SecurityMode uint16
	Capabilities uint32
	Channel      uint32
	PreviousID   uint64
	SecurityBlob []byte
}

type SessionSetupResponse struct {
	SessionFlags uint16
	SecurityBlob []byte
}

type CreateRequest struct {
	SecurityFlags        uint8
	RequestedOplockLevel uint8
	ImpersonationLevel   uint32
	SmbCreateFlags       uint64
	Reserved             uint64
	DesiredAccess        uint32
	FileAttributes       uint32
	ShareAccess          uint32
	CreateDisposition    uint32
	CreateOptions        uint32
	Name                 []byte
	CreateContextData    []byte
	Contexts             []CreateContext
}

type CreateResponse struct {
	OplockLevel       uint8
	ResponseAction    uint8
	CreationTime      uint64
	LastAccessTime    uint64
	LastWriteTime     uint64
	ChangeTime        uint64
	AllocationSize    uint64
	EndOfFile         uint64
	FileAttributes    uint32
	Reserved2         uint32
	CreateContextData []byte
	Contexts          []CreateContext
}

type NegotiateContext struct {
	Type uint16
	Data []byte
}

type CreateContext struct {
	Name []byte
	Data []byte
}

type CompressionTransform struct {
	OriginalCompressedSegmentSize uint32
	CompressionAlgorithm          uint16
	Flags                         uint16
	Offset                        uint32
	CompressedPayload             []byte
	UncompressedPayload           []byte
	ChainedEntries                []CompressionEntry
}

type CompressionEntry struct {
	OriginalSize         uint32
	CompressionAlgorithm uint16
	Flags                uint16
	CompressedPayload    []byte
	UncompressedPayload  []byte
}
