package zktree

import (
	"sort"
	"sync"
)

// EventType enumerates the watcher notifications produced by the tree.
type EventType int

const (
	// NodeCreated fires when the watched node is created.
	NodeCreated EventType = iota + 1
	// NodeDeleted fires when the watched node is deleted.
	NodeDeleted
	// NodeDataChanged fires when the watched node's data is replaced.
	NodeDataChanged
	// NodeChildrenChanged fires when a child of the watched node changes.
	NodeChildrenChanged
)

// String returns the ZooKeeper-style name of the event type.
func (e EventType) String() string {
	switch e {
	case NodeCreated:
		return "NodeCreated"
	case NodeDeleted:
		return "NodeDeleted"
	case NodeDataChanged:
		return "NodeDataChanged"
	case NodeChildrenChanged:
		return "NodeChildrenChanged"
	default:
		return "Unknown"
	}
}

// Watcher receives tree events. Implementations must be safe for concurrent
// use and must not call back into the engine from Process, since events are
// delivered while no tree lock is held but delivery order is serialized.
type Watcher interface {
	Process(Event)
}

// WatcherFunc adapts a function into a Watcher.
type WatcherFunc func(Event)

// Process implements Watcher.
func (f WatcherFunc) Process(e Event) { f(e) }

// ChanWatcher delivers events to a Go channel. Use a buffered channel to
// avoid stalling event delivery.
type ChanWatcher struct {
	ch chan Event
}

// NewChanWatcher creates a channel-backed watcher with the given buffer size.
func NewChanWatcher(buffer int) *ChanWatcher {
	return &ChanWatcher{ch: make(chan Event, buffer)}
}

// Process implements Watcher.
func (w *ChanWatcher) Process(e Event) { w.ch <- e }

// Chan returns the underlying event channel.
func (w *ChanWatcher) Chan() <-chan Event { return w.ch }

// Event is a single notification delivered to a fixed set of watchers.
type Event struct {
	Type     EventType
	Path     string
	Zxid     int64
	EventSeq uint64 // commit-wide monotonic sequence for strict delivery order
	watchers []Watcher
}

// Watchers returns a snapshot of the watchers that must receive this event.
func (e Event) Watchers() []Watcher {
	out := make([]Watcher, len(e.watchers))
	copy(out, e.watchers)
	return out
}

// Commit is the atomic result of a tree mutation: one terminal zxid plus every
// event produced, in deterministic delivery order.
type Commit struct {
	Zxid   int64
	Events []Event
}

type watch struct {
	id        uint64
	path      string
	watcher   Watcher
	recursive bool
}

// dispatcher stores watch registrations and serializes event delivery.
// One-time watches are removed while the registry lock is held, before the
// corresponding Event is even built, which guarantees exactly-once delivery
// under concurrent mutations.
type dispatcher struct {
	mu        sync.Mutex
	nextID    uint64
	nextSeq   uint64
	watches   map[uint64]*watch
	oneTime   map[string]map[uint64]*watch
	recursive map[string]map[uint64]*watch
	notifyMu  sync.Mutex
}

func newDispatcher() *dispatcher {
	return &dispatcher{
		watches:   make(map[uint64]*watch),
		oneTime:   make(map[string]map[uint64]*watch),
		recursive: make(map[string]map[uint64]*watch),
	}
}

// AddOneTime registers a watcher that fires at most once and is atomically
// removed when it fires or when it is explicitly cancelled.
func (d *dispatcher) AddOneTime(path string, w Watcher) (uint64, error) {
	if err := validatePath(path); err != nil {
		return 0, err
	}
	if w == nil {
		panic("zktree: nil watcher")
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.addLocked(path, w, false), nil
}

// AddRecursive registers a persistent recursive watcher covering the path and
// all of its descendants. It survives every notification until cancelled.
func (d *dispatcher) AddRecursive(path string, w Watcher) (uint64, error) {
	if err := validatePath(path); err != nil {
		return 0, err
	}
	if w == nil {
		panic("zktree: nil watcher")
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.addLocked(path, w, true), nil
}

func (d *dispatcher) addLocked(path string, w Watcher, recursive bool) uint64 {
	d.nextID++
	entry := &watch{id: d.nextID, path: path, watcher: w, recursive: recursive}
	d.watches[entry.id] = entry
	index := d.oneTime
	if recursive {
		index = d.recursive
	}
	set := index[path]
	if set == nil {
		set = make(map[uint64]*watch)
		index[path] = set
	}
	set[entry.id] = entry
	return entry.id
}

// Remove cancels a registration. It reports whether a watcher was removed.
func (d *dispatcher) Remove(id uint64) bool {
	d.mu.Lock()
	defer d.mu.Unlock()
	entry, ok := d.watches[id]
	if !ok {
		return false
	}
	delete(d.watches, id)
	index := d.oneTime
	if entry.recursive {
		index = d.recursive
	}
	if set := index[entry.path]; set != nil {
		delete(set, id)
		if len(set) == 0 {
			delete(index, entry.path)
		}
	}
	return true
}

// WatchCount reports the number of live registrations.
func (d *dispatcher) WatchCount() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return len(d.watches)
}

// coversLocked reports whether a watch registered at watchPath covers target.
func coversLocked(watchPath, target string) bool {
	if watchPath == target {
		return true
	}
	if watchPath == "/" {
		return true
	}
	prefix := watchPath + "/"
	return len(target) > len(prefix) && target[:len(prefix)] == prefix
}

// takeExactOneTimeLocked removes and returns one-time watches at the path.
func (d *dispatcher) takeExactOneTimeLocked(path string) []*watch {
	set := d.oneTime[path]
	if len(set) == 0 {
		return nil
	}
	out := make([]*watch, 0, len(set))
	for id, entry := range set {
		out = append(out, entry)
		delete(set, id)
		delete(d.watches, id)
	}
	delete(d.oneTime, path)
	return out
}

// recursiveCoveringLocked returns persistent recursive watchers covering path.
func (d *dispatcher) recursiveCoveringLocked(path string) []*watch {
	var out []*watch
	for watchPath, set := range d.recursive {
		if !coversLocked(watchPath, path) {
			continue
		}
		for _, entry := range set {
			out = append(out, entry)
		}
	}
	return out
}

// newEventLocked merges one-time and recursive registrations into one event,
// ordered by monotonic registration id for deterministic delivery.
func (d *dispatcher) newEventLocked(typ EventType, path string, zxid int64, oneTime, recursive []*watch) Event {
	all := append(oneTime, recursive...)
	sort.Slice(all, func(i, j int) bool { return all[i].id < all[j].id })
	watchers := make([]Watcher, len(all))
	for i, entry := range all {
		watchers[i] = entry.watcher
	}
	d.nextSeq++
	return Event{Type: typ, Path: path, Zxid: zxid, EventSeq: d.nextSeq, watchers: watchers}
}

// buildDeleteEventsLocked produces, in ZooKeeper order, the NodeDeleted event
// for the removed node followed by the parent's NodeChildrenChanged event.
func (d *dispatcher) buildDeleteEventsLocked(node, parent *Node, zxid int64) []Event {
	deletedOneTime := d.takeExactOneTimeLocked(node.Path)
	deletedRecursive := d.recursiveCoveringLocked(node.Path)
	parentOneTime := d.takeExactOneTimeLocked(parent.Path)
	parentRecursive := d.recursiveCoveringLocked(parent.Path)

	events := []Event{
		d.newEventLocked(NodeDeleted, node.Path, zxid, deletedOneTime, deletedRecursive),
		d.newEventLocked(NodeChildrenChanged, parent.Path, zxid, parentOneTime, parentRecursive),
	}
	return events
}

// buildCreateEventsLocked produces the NodeCreated event for the new node and
// the parent's NodeChildrenChanged event.
func (d *dispatcher) buildCreateEventsLocked(parent, child *Node, zxid int64) []Event {
	createdOneTime := d.takeExactOneTimeLocked(child.Path)
	createdRecursive := d.recursiveCoveringLocked(child.Path)
	parentOneTime := d.takeExactOneTimeLocked(parent.Path)
	parentRecursive := d.recursiveCoveringLocked(parent.Path)

	return []Event{
		d.newEventLocked(NodeCreated, child.Path, zxid, createdOneTime, createdRecursive),
		d.newEventLocked(NodeChildrenChanged, parent.Path, zxid, parentOneTime, parentRecursive),
	}
}

// buildDataEventsLocked produces the NodeDataChanged event for a node.
func (d *dispatcher) buildDataEventsLocked(node *Node, zxid int64) []Event {
	oneTime := d.takeExactOneTimeLocked(node.Path)
	recursive := d.recursiveCoveringLocked(node.Path)
	return []Event{d.newEventLocked(NodeDataChanged, node.Path, zxid, oneTime, recursive)}
}

// dispatch delivers events serially in their committed order. It never blocks
// tree mutations: registrations are only touched during event construction.
func (d *dispatcher) dispatch(events []Event) {
	d.notifyMu.Lock()
	defer d.notifyMu.Unlock()
	for _, event := range events {
		for _, w := range event.watchers {
			w.Process(event)
		}
	}
}
