package spicestream

import "fmt"

const (
	FullHeaderSize       = 18
	MiniHeaderSize       = 6
	SubMessageHeaderSize = 6
	SubListCountSize     = 2

	DefaultMaxBodySize uint32 = 16 << 20
	HardMaxBodySize    uint32 = 16 << 20

	defaultReadBufferSize = 64 << 10
	minReadBufferSize     = 4 << 10
)

type Format uint8

const (
	FormatFull Format = iota
	FormatMini
)

func (f Format) HeaderSize() int {
	switch f {
	case FormatFull:
		return FullHeaderSize
	case FormatMini:
		return MiniHeaderSize
	default:
		return 0
	}
}

func (f Format) String() string {
	switch f {
	case FormatFull:
		return "SpiceDataHeader"
	case FormatMini:
		return "SpiceMiniDataHeader"
	default:
		return fmt.Sprintf("Format(%d)", uint8(f))
	}
}

type Direction uint8

const (
	DirectionBoth Direction = iota
	DirectionServerToClient
	DirectionClientToServer
)

func (d Direction) String() string {
	switch d {
	case DirectionBoth:
		return "bidirectional"
	case DirectionServerToClient:
		return "server-to-client"
	case DirectionClientToServer:
		return "client-to-server"
	default:
		return fmt.Sprintf("Direction(%d)", uint8(d))
	}
}

type ChannelType uint32

const (
	ChannelUnspecified ChannelType = 0
	ChannelMain        ChannelType = 1
	ChannelDisplay     ChannelType = 2
	ChannelInputs      ChannelType = 3
	ChannelCursor      ChannelType = 4
	ChannelPlayback    ChannelType = 5
	ChannelRecord      ChannelType = 6
	ChannelTunnel      ChannelType = 7
	ChannelSmartcard   ChannelType = 8
	ChannelUSBRedir    ChannelType = 9
	ChannelPort        ChannelType = 10
	ChannelWebDAV      ChannelType = 11
)

func (c ChannelType) Known() bool {
	switch c {
	case ChannelMain,
		ChannelDisplay,
		ChannelInputs,
		ChannelCursor,
		ChannelPlayback,
		ChannelRecord,
		ChannelTunnel,
		ChannelSmartcard,
		ChannelUSBRedir,
		ChannelPort,
		ChannelWebDAV:
		return true
	default:
		return false
	}
}

func (c ChannelType) String() string {
	switch c {
	case ChannelUnspecified:
		return "unspecified"
	case ChannelMain:
		return "main"
	case ChannelDisplay:
		return "display"
	case ChannelInputs:
		return "inputs"
	case ChannelCursor:
		return "cursor"
	case ChannelPlayback:
		return "playback"
	case ChannelRecord:
		return "record"
	case ChannelTunnel:
		return "tunnel"
	case ChannelSmartcard:
		return "smartcard"
	case ChannelUSBRedir:
		return "usbredir"
	case ChannelPort:
		return "port"
	case ChannelWebDAV:
		return "webdav"
	default:
		return fmt.Sprintf("Channel(%d)", uint32(c))
	}
}

const (
	MessageCommonMigrate        uint16 = 1
	MessageCommonMigrateData    uint16 = 2
	MessageCommonSetAck         uint16 = 3
	MessageCommonPing           uint16 = 4
	MessageCommonWaitForChannel uint16 = 5
	MessageCommonDisconnecting  uint16 = 6
	MessageCommonNotify         uint16 = 7
	MessageFirstChannelSpecific uint16 = 101

	MessageDisplayDrawFill  uint16 = 302
	MessageDisplayDrawCopy  uint16 = 304
	MessageDisplayComposite uint16 = 318
)
