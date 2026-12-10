package boltcodec

const (
	CommandRPCRequest        uint16 = 0
	CommandRPCResponse       uint16 = 1
	CommandHeartbeatRequest  uint16 = 2
	CommandHeartbeatResponse uint16 = 3
)

type frameLengths struct {
	class   uint16
	header  uint16
	content uint32
}
