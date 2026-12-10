package ads

import (
	"fmt"
)

// DefaultMaxPayload is the default per-connection buffer and declared-payload
// limit (4 MiB).
const DefaultMaxPayload = 4 << 20

// AMS/TCP envelope constants.
const (
	tcpHeaderLen    = 6  // leading AMS/TCP header before the length field
	minFrameLen     = 42 // minimum complete frame: 6 + 4 + 16 routes + 16 ADS header
	adsHeaderLen    = 16 // command(2)+flags(2)+length(4)+error(4)+invokeID(4)
	adsHeaderOffset = 26 // byte offset where the ADS header begins
	adsBodyOffset   = 42 // byte offset where the ADS payload body begins
	envelopeLen     = 26 // 6 leading + 4 length + 16 routing bytes
	netIDLen        = 6  // AMS Net ID length
	amsPortLen      = 2
	routePartLen    = netIDLen + amsPortLen // 8
	dataLenFieldLen = 4
)

// AMS/TCP command identifiers (first two bytes of every frame).
const (
	CmdAMSCommand uint16 = 0x0000 // ADS command
	CmdAMSNoData  uint16 = 0x0001 // keep-alive / no ADS data
)

// AMS/TCP state flags (bytes 6-7 of the frame header).
const (
	FlagResponse  uint16 = 0x0001
	FlagNoReturn  uint16 = 0x0002
	FlagADS       uint16 = 0x0004
	FlagNoADS     uint16 = 0x0008
	knownFlagMask uint16 = 0x000F
)

// ADS command identifiers carried inside AMS/TCP ADS frames.
const (
	CmdReadDeviceInfo        uint16 = 1
	CmdRead                  uint16 = 2
	CmdWrite                 uint16 = 3
	CmdReadState             uint16 = 4
	CmdWriteControl          uint16 = 5
	CmdAddDeviceNotification uint16 = 6
	CmdDelDeviceNotification uint16 = 7
	CmdDeviceNotification    uint16 = 8
	CmdReadWrite             uint16 = 9
)

// NetID is a six-byte AMS Net ID such as "192.168.0.1.1.1".
type NetID [6]byte

// String renders the Net ID in dotted notation.
func (n NetID) String() string {
	return fmt.Sprintf("%d.%d.%d.%d.%d.%d", n[0], n[1], n[2], n[3], n[4], n[5])
}

// Addr is an AMS routing endpoint: a Net ID plus an AMS port.
type Addr struct {
	NetID NetID
	Port  uint16
}

// Frame is one decoded AMS/TCP message.
//
// For CmdAMSCommand frames Payload is a typed ADS command body. For
// CmdAMSNoData frames Payload is nil and Data holds the optional raw tail.
type Frame struct {
	TCPCommand uint16
	Flags      uint16
	Target     Addr
	Source     Addr
	Command    uint16
	StateFlags uint16
	Error      uint32
	InvokeID   uint32
	Payload    Payload
	// Data is the raw ADS data area for frames without a typed payload
	// (for example keep-alive frames).
	Data []byte
}

// Payload is a typed ADS command body.
type Payload interface {
	// ADSCommand returns the ADS command identifier.
	ADSCommand() uint16
	// marshal appends the binary body to dst and returns the new slice.
	marshal(dst []byte) ([]byte, error)
}

// ReadDeviceInfoRequest has no body.
type ReadDeviceInfoRequest struct{}

func (*ReadDeviceInfoRequest) ADSCommand() uint16 { return CmdReadDeviceInfo }

// ReadDeviceInfoResponse is the device information answer.
type ReadDeviceInfoResponse struct {
	MajorVersion uint8
	MinorVersion uint8
	VersionBuild uint16
	DeviceName   string // up to 16 bytes, zero padding is handled internally
}

func (*ReadDeviceInfoResponse) ADSCommand() uint16 { return CmdReadDeviceInfo }

// ReadRequest reads Length bytes at IndexGroup/IndexOffset.
type ReadRequest struct {
	IndexGroup  uint32
	IndexOffset uint32
	Length      uint32
}

func (*ReadRequest) ADSCommand() uint16 { return CmdRead }

// ReadResponse carries the data and an ADS result code.
type ReadResponse struct {
	Result uint32
	Data   []byte
}

func (*ReadResponse) ADSCommand() uint16 { return CmdRead }

// WriteRequest writes Data at IndexGroup/IndexOffset.
type WriteRequest struct {
	IndexGroup  uint32
	IndexOffset uint32
	Data        []byte
}

func (*WriteRequest) ADSCommand() uint16 { return CmdWrite }

// WriteResponse is the write answer.
type WriteResponse struct {
	Result uint32
}

func (*WriteResponse) ADSCommand() uint16 { return CmdWrite }

// ReadStateRequest has no body.
type ReadStateRequest struct{}

func (*ReadStateRequest) ADSCommand() uint16 { return CmdReadState }

// ReadStateResponse reports ADS and device states.
type ReadStateResponse struct {
	ADSState    uint16
	DeviceState uint16
}

func (*ReadStateResponse) ADSCommand() uint16 { return CmdReadState }

// WriteControlRequest changes ADS/device state and may carry data.
type WriteControlRequest struct {
	ADSState    uint16
	DeviceState uint16
	Data        []byte
}

func (*WriteControlRequest) ADSCommand() uint16 { return CmdWriteControl }

// WriteControlResponse is the control answer.
type WriteControlResponse struct {
	Result uint32
}

func (*WriteControlResponse) ADSCommand() uint16 { return CmdWriteControl }

// AddDeviceNotificationRequest registers a notification.
type AddDeviceNotificationRequest struct {
	IndexGroup       uint32
	IndexOffset      uint32
	Length           uint32
	TransmissionMode uint32
	MaxDelay         uint32
	CycleTime        uint32
	Reserved         uint32
}

func (*AddDeviceNotificationRequest) ADSCommand() uint16 { return CmdAddDeviceNotification }

// AddDeviceNotificationResponse returns a handle and an ADS result code.
type AddDeviceNotificationResponse struct {
	Result uint32
	Handle uint32
}

func (*AddDeviceNotificationResponse) ADSCommand() uint16 { return CmdAddDeviceNotification }

// DeleteDeviceNotificationRequest removes a notification handle.
type DeleteDeviceNotificationRequest struct {
	Handle uint32
}

func (*DeleteDeviceNotificationRequest) ADSCommand() uint16 { return CmdDelDeviceNotification }

// DeleteDeviceNotificationResponse is the deletion answer.
type DeleteDeviceNotificationResponse struct {
	Result uint32
}

func (*DeleteDeviceNotificationResponse) ADSCommand() uint16 { return CmdDelDeviceNotification }

// NotificationSample is one entry of a DeviceNotification frame.
type NotificationSample struct {
	Handle uint32
	Data   []byte
}

// DeviceNotificationRequest carries one or more notification samples.
type DeviceNotificationRequest struct {
	Samples []NotificationSample
}

func (*DeviceNotificationRequest) ADSCommand() uint16 { return CmdDeviceNotification }

// DeviceNotificationResponse has no body.
type DeviceNotificationResponse struct{}

func (*DeviceNotificationResponse) ADSCommand() uint16 { return CmdDeviceNotification }

// ReadWriteRequest writes Data and requests ReadLength bytes back.
type ReadWriteRequest struct {
	IndexGroup  uint32
	IndexOffset uint32
	ReadLength  uint32
	Data        []byte
}

func (*ReadWriteRequest) ADSCommand() uint16 { return CmdReadWrite }

// ReadWriteResponse is the read-write answer.
type ReadWriteResponse struct {
	Result uint32
	Data   []byte
}

func (*ReadWriteResponse) ADSCommand() uint16 { return CmdReadWrite }
