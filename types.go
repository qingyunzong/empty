package taskstate

import (
	"bytes"
	"fmt"
	"time"
)

// State is the lifecycle state of a task.
type State uint8

const (
	StatePending State = iota + 1
	StateLeased
	StateCompleted
	StateFailed
	StateCancelled
)

// String returns the stable, lower-case name of a state.
func (s State) String() string {
	switch s {
	case StatePending:
		return "pending"
	case StateLeased:
		return "leased"
	case StateCompleted:
		return "completed"
	case StateFailed:
		return "failed"
	case StateCancelled:
		return "cancelled"
	default:
		return fmt.Sprintf("state(%d)", uint8(s))
	}
}

// Terminal reports whether no further work may be performed for the state.
func (s State) Terminal() bool {
	return s == StateCompleted || s == StateFailed || s == StateCancelled
}

// Task is a point-in-time copy of a task. Payload and Result are copied when
// returned by Store methods.
type Task struct {
	ID        string
	State     State
	Payload   []byte
	Owner     string
	Token     uint64
	ExpiresAt time.Time
	Result    []byte
	Reason    string
	CreatedAt time.Time
	UpdatedAt time.Time
}

// TaskStore is an alias for Store.
type TaskStore = Store

// Lease authorizes one owner to renew or finish a task. Token is a fencing
// token that changes on every claim.
type Lease struct {
	TaskID    string
	Owner     string
	Token     uint64
	ExpiresAt time.Time
}

// Expired reports whether the lease is no longer valid at now. The lease is
// valid for the half-open interval [claim, ExpiresAt).
func (l Lease) Expired(now time.Time) bool {
	return !now.Before(l.ExpiresAt)
}

// Stats is a consistent snapshot of task counts.
type Stats struct {
	Total       int
	Pending     int
	Leased      int
	Completed   int
	Failed      int
	Cancelled   int
	LastSeq     uint64
	NextToken   uint64
	WALBytes    int64
	SnapshotSeq uint64
}

// Recovery describes the result of loading a WAL.
type Recovery struct {
	Replayed       uint64
	TruncatedBytes int64
	SnapshotSeq    uint64
	BaseSeq        uint64
	LastSeq        uint64
}

type taskRecord struct {
	id        string
	state     State
	payload   []byte
	owner     string
	token     uint64
	expiresAt int64
	result    []byte
	reason    string
	createdAt int64
	updatedAt int64
	queued    bool
}

func (r *taskRecord) cloneTask() Task {
	t := Task{
		ID:        r.id,
		State:     r.state,
		Owner:     r.owner,
		Token:     r.token,
		Reason:    r.reason,
		CreatedAt: unixTime(r.createdAt),
		UpdatedAt: unixTime(r.updatedAt),
	}
	if len(r.payload) != 0 {
		t.Payload = append([]byte(nil), r.payload...)
	}
	if len(r.result) != 0 {
		t.Result = append([]byte(nil), r.result...)
	}
	if r.state == StateLeased {
		t.ExpiresAt = unixTime(r.expiresAt)
	}
	return t
}

func unixTime(ns int64) time.Time {
	return time.Unix(0, ns).UTC()
}

func leaseExpiry(now int64, ttl time.Duration) int64 {
	d := ttl.Nanoseconds()
	const maxInt64 = int64(^uint64(0) >> 1)
	if d > 0 && now > maxInt64-d {
		return maxInt64
	}
	return now + d
}

func equalBytes(a, b []byte) bool {
	return bytes.Equal(a, b)
}
