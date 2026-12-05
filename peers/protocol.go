// Package peers implements an HAProxy-style incremental stick-table
// replication protocol over pluggable transports.
//
// Every local mutation is assigned a monotonically increasing local update ID
// and appended to an ordered update log. Each connected peer tracks an
// acknowledged high-water mark (acked_id). Reconnecting or newly joining peers
// are first put through a full-table "teaching" snapshot and then catch up
// incrementally.
package peers

import (
	"time"

	"prescreen.local/ps-997a4e951a/sticktable"
)

// MessageType enumerates the Peers protocol messages.
type MessageType uint8

// Supported message types.
const (
	MsgHello MessageType = iota + 1
	MsgBegin
	MsgUpdate
	MsgEnd
	MsgAck
)

// OpType distinguishes shard upserts from key-level purges.
type OpType uint8

// Record operation kinds.
const (
	OpUpsert OpType = iota + 1
	OpPurge
)

// Record is one ordered local update log entry.
type Record struct {
	// ID is the per-node monotonic update ID (local_id).
	ID uint64
	// Op selects an upsert of Shard or a full-key purge of Key.
	Op  OpType
	Key sticktable.Key
	// Shard is populated for OpUpsert and carries the post-mutation snapshot.
	Shard sticktable.Shard
}

// Message is the single envelope exchanged between engines.
type Message struct {
	Type MessageType

	// From / To identify the sending and receiving nodes.
	From sticktable.NodeID
	To   sticktable.NodeID

	// Hello and Ack fields.
	// BaselineID is the local update ID at which a teaching snapshot starts;
	// after End, incremental resumes at BaselineID+1.
	BaselineID uint64
	AckID      uint64

	// Teaching marks Begin/End/Update batches belonging to a full snapshot.
	Teaching bool

	// Batch carries one or more ordered records for MsgUpdate.
	Batch []Record

	// Timestamp is informational, populated for Hello.
	Timestamp time.Time
}

// Transport abstracts a link between two engines. Implementations must
// preserve per-pair message ordering (TCP and the in-memory mesh do).
type Transport interface {
	Send(msg Message) error
}
