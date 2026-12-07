package keyshared

import "sort"

// Message is a log entry to be dispatched. EntryID must be the message's
// position in the underlying log and is expected to be handed to Dispatch
// in monotonically increasing order.
type Message struct {
	EntryID int64
	Key     string
}

// Dispatcher ties the sticky hash-range router, the ack tracker and the
// recently-joined barrier together into a Key_Shared subscription
// dispatcher. It is not safe for concurrent use; serialize calls at the
// subscription level.
type Dispatcher struct {
	router        *StickyHashRangeRouter
	tracker       *AckTracker
	barrier       *Barrier
	deliver       func(consumerID string, msg Message)
	maxDispatched int64
	blocked       map[uint32][]Message // keyHash -> pending messages, ascending EntryID
}

// NewDispatcher creates a dispatcher. deliver is invoked synchronously for
// every message handed to a consumer. replicas tunes the router's ring
// density (<= 0 defaults to 100).
func NewDispatcher(replicas int, deliver func(consumerID string, msg Message)) *Dispatcher {
	tracker := NewAckTracker()
	return &Dispatcher{
		router:        NewStickyHashRangeRouter(replicas),
		tracker:       tracker,
		barrier:       NewBarrier(tracker),
		deliver:       deliver,
		maxDispatched: -1,
		blocked:       make(map[uint32][]Message),
	}
}

// Router exposes the underlying sticky hash-range router.
func (d *Dispatcher) Router() *StickyHashRangeRouter { return d.router }

// Tracker exposes the underlying ack tracker.
func (d *Dispatcher) Tracker() *AckTracker { return d.tracker }

// Barrier exposes the underlying recently-joined barrier.
func (d *Dispatcher) Barrier() *Barrier { return d.barrier }

// AddConsumer registers a consumer, records its joinPosition at the current
// maximum dispatched position, and returns its newly assigned hash ranges.
func (d *Dispatcher) AddConsumer(id string) []HashRange {
	ranges := d.router.AddConsumer(id)
	d.barrier.Add(id, d.maxDispatched)
	d.flushBlocked()
	return ranges
}

// RemoveConsumer unregisters a consumer (scale-in or disconnect). Only the
// consumer's unacknowledged in-flight holes are redelivered, in entry
// order, each routed to the key's new owner. Already-acked positions stay
// acked in the interval set.
func (d *Dispatcher) RemoveConsumer(id string) {
	d.barrier.Remove(id)
	unacked := d.tracker.RemoveConsumer(id)
	d.router.RemoveConsumer(id)
	for _, m := range unacked {
		d.route(Message{EntryID: m.EntryID, Key: m.Key})
	}
	d.barrier.Cleanup()
	d.flushBlocked()
}

// Dispatch routes one message to the owner of its key. It returns the
// selected consumer and whether the message was handed to deliver
// immediately; a false second return value means the message was withheld
// by the ordering barrier (or no consumer exists yet).
func (d *Dispatcher) Dispatch(msg Message) (string, bool) {
	d.tracker.EnsureBase(msg.EntryID - 1)
	if msg.EntryID > d.maxDispatched {
		d.maxDispatched = msg.EntryID
	}
	return d.route(msg)
}

func (d *Dispatcher) route(msg Message) (string, bool) {
	kh := KeyHashOf(msg.Key)
	consumer, ok := d.router.Select(kh)
	if !ok {
		return "", false
	}
	if d.barrier.ShouldBlock(consumer, kh, msg.EntryID) {
		d.enqueueBlocked(kh, msg)
		return "", false
	}
	if err := d.tracker.Track(msg.EntryID, kh, consumer, msg.Key); err != nil {
		return "", false
	}
	d.deliver(consumer, msg)
	return consumer, true
}

func (d *Dispatcher) enqueueBlocked(kh uint32, msg Message) {
	q := d.blocked[kh]
	i := sort.Search(len(q), func(i int) bool { return q[i].EntryID >= msg.EntryID })
	q = append(q, Message{})
	copy(q[i+1:], q[i:])
	q[i] = msg
	d.blocked[kh] = q
}

// Ack records an individual acknowledgement and releases any barrier-blocked
// messages whose predecessors have now drained.
func (d *Dispatcher) Ack(consumerID string, entryID int64) error {
	if err := d.tracker.Ack(consumerID, entryID); err != nil {
		return err
	}
	d.barrier.Cleanup()
	d.flushBlocked()
	return nil
}

// flushBlocked repeatedly scans the blocked queues and releases every
// message whose key no longer has a foreign in-flight predecessor.
func (d *Dispatcher) flushBlocked() {
	for progress := true; progress; {
		progress = false
		for kh, q := range d.blocked {
			for len(q) > 0 {
				msg := q[0]
				consumer, ok := d.router.Select(kh)
				if !ok || d.barrier.ShouldBlock(consumer, kh, msg.EntryID) {
					break
				}
				if err := d.tracker.Track(msg.EntryID, kh, consumer, msg.Key); err != nil {
					break
				}
				d.blocked[kh] = q[1:]
				q = q[1:]
				d.deliver(consumer, msg)
				progress = true
			}
			if len(d.blocked[kh]) == 0 {
				delete(d.blocked, kh)
			}
		}
	}
}

// MarkDeletePosition mirrors the tracker's cursor.
func (d *Dispatcher) MarkDeletePosition() int64 { return d.tracker.MarkDeletePosition() }

// BlockedCount returns the number of messages currently withheld by the
// ordering barrier.
func (d *Dispatcher) BlockedCount() int {
	n := 0
	for _, q := range d.blocked {
		n += len(q)
	}
	return n
}
