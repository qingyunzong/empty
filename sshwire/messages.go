package sshwire

import "errors"

// SSH message numbers used by this package (RFC 4253 section 12,
// RFC 4254 section 9).
const (
	MsgDisconnect      byte = 1
	MsgIgnore          byte = 2
	MsgUnimplemented   byte = 3
	MsgDebug           byte = 4
	MsgServiceRequest  byte = 5
	MsgServiceAccept   byte = 6
	MsgKEXInit         byte = 20
	MsgNewKeys         byte = 21
	MsgChannelOpen     byte = 90
	MsgChannelConfirm  byte = 91
	MsgChannelFailure  byte = 92
	MsgChannelWindow   byte = 93
	MsgChannelData     byte = 94
	MsgChannelExtended byte = 95
	MsgChannelEOF      byte = 96
	MsgChannelClose    byte = 97
	MsgChannelRequest  byte = 98
	MsgChannelSuccess  byte = 99
)

// KEXInit is a parsed SSH_MSG_KEXINIT payload (RFC 4253 section 8). The name
// lists alias the original payload buffer; Cookie is a 16-byte alias too.
type KEXInit struct {
	Cookie                []byte
	KEXAlgorithms         [][]byte
	ServerHostKeyAlgs     [][]byte
	EncryptionC2S         [][]byte
	EncryptionS2C         [][]byte
	MACC2S                [][]byte
	MACS2C                [][]byte
	CompressionC2S        [][]byte
	CompressionS2C        [][]byte
	LanguagesC2S          [][]byte
	LanguagesS2C          [][]byte
	FirstKEXPacketFollows bool
}

// ParseKEXInit parses a packet payload beginning with SSH_MSG_KEXINIT.
func ParseKEXInit(payload []byte) (*KEXInit, error) {
	c := NewCursor(payload)
	msgType := c.Byte()
	if c.Err() != nil {
		return nil, c.Err()
	}
	if msgType != MsgKEXInit {
		return nil, fail(0, "kexinit", ErrUnexpectedType, "message is not SSH_MSG_KEXINIT")
	}
	k := &KEXInit{
		Cookie:            c.Bytes(),
		KEXAlgorithms:     c.NameList(),
		ServerHostKeyAlgs: c.NameList(),
		EncryptionC2S:     c.NameList(),
		EncryptionS2C:     c.NameList(),
		MACC2S:            c.NameList(),
		MACS2C:            c.NameList(),
		CompressionC2S:    c.NameList(),
		CompressionS2C:    c.NameList(),
		LanguagesC2S:      c.NameList(),
		LanguagesS2C:      c.NameList(),
	}
	if c.Err() != nil {
		return nil, c.Err()
	}
	if len(k.Cookie) != 16 {
		return nil, fail(0, "kexinit", ErrMalformedNameList, "cookie must be 16 bytes")
	}
	follows := c.Bool()
	reserved := c.Uint32()
	if c.Err() != nil {
		return nil, c.Err()
	}
	if reserved != 0 {
		return nil, fail(0, "kexinit", ErrReservedNonZero, "trailing reserved uint32 is not zero")
	}
	k.FirstKEXPacketFollows = follows
	if err := c.Close(); err != nil {
		return nil, err
	}
	return k, nil
}

// ChannelMessage is a parsed RFC 4254 section 5.1 channel control frame.
// Fields are populated according to Type; unused fields keep zero values.
// Open-specific fields (ChannelType, InitialWindow, MaxPacket) are only set
// for SSH_MSG_CHANNEL_OPEN; Reason/Description only for OPEN_FAILURE.
type ChannelMessage struct {
	Type          byte
	Recipient     uint32 // recipient channel (all control frames)
	Sender        uint32 // sender channel (OPEN / OPEN_CONFIRMATION)
	InitialWindow uint32 // OPEN / OPEN_CONFIRMATION
	MaxPacket     uint32 // OPEN / OPEN_CONFIRMATION
	ChannelType   []byte // OPEN
	BytesToAdd    uint32 // WINDOW_ADJUST
	Reason        uint32 // OPEN_FAILURE
	Description   []byte // OPEN_FAILURE
	Language      []byte // OPEN_FAILURE
}

// ParseChannelControl parses a channel open/confirmation/failure/window/
// eof/close payload (message numbers 90-93, 96-97). Data-bearing messages
// (94, 95, 98, 99) are intentionally rejected as they are not control frames.
func ParseChannelControl(payload []byte) (*ChannelMessage, error) {
	c := NewCursor(payload)
	msgType := c.Byte()
	if c.Err() != nil {
		return nil, c.Err()
	}
	m := &ChannelMessage{Type: msgType}
	switch msgType {
	case MsgChannelOpen:
		m.ChannelType = c.String()
		m.Sender = c.Uint32()
		m.InitialWindow = c.Uint32()
		m.MaxPacket = c.Uint32()
	case MsgChannelConfirm:
		m.Recipient = c.Uint32()
		m.Sender = c.Uint32()
		m.InitialWindow = c.Uint32()
		m.MaxPacket = c.Uint32()
	case MsgChannelFailure:
		m.Recipient = c.Uint32()
		m.Reason = c.Uint32()
		m.Description = c.String()
		m.Language = c.String()
	case MsgChannelWindow:
		m.Recipient = c.Uint32()
		m.BytesToAdd = c.Uint32()
	case MsgChannelEOF, MsgChannelClose:
		m.Recipient = c.Uint32()
	default:
		return nil, fail(0, "channel", ErrUnexpectedType, "not a channel control message")
	}
	if err := c.Close(); err != nil {
		return nil, err
	}
	if m.Type == MsgChannelOpen && len(m.ChannelType) == 0 {
		return nil, errors.New("sshwire: empty channel type in CHANNEL_OPEN")
	}
	return m, nil
}
