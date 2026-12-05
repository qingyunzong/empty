package zktree

import (
	"errors"
	"fmt"
	"path"
	"sort"
	"strings"
	"sync"
)

// NodeType enumerates the node semantics supported by the tree.
type NodeType int

const (
	// Persistent nodes outlive their creator.
	Persistent NodeType = iota
	// Ephemeral nodes are bound to a session and removed when it ends.
	Ephemeral
	// PersistentSequential is a persistent node with a monotonic 10-digit suffix.
	PersistentSequential
	// EphemeralSequential is an ephemeral node with a monotonic 10-digit suffix.
	EphemeralSequential
	// Container nodes are recycled once their last child is removed.
	Container
)

// IsEphemeral reports whether the type is bound to a session.
func (n NodeType) IsEphemeral() bool {
	return n == Ephemeral || n == EphemeralSequential
}

// IsSequential reports whether the type receives a 10-digit sequence suffix.
func (n NodeType) IsSequential() bool {
	return n == PersistentSequential || n == EphemeralSequential
}

// Stat mirrors the subset of a ZooKeeper Stat that this engine maintains.
type Stat struct {
	Czxid          int64
	Mzxid          int64
	Pzxid          int64
	Version        int32
	Cversion       int32
	Aversion       int32
	EphemeralOwner int64
	DataLength     int32
	NumChildren    int32
	Ctime          int64
	Mtime          int64
}

// Node is a single entry in the hierarchy.
type Node struct {
	Path string
	Type NodeType
	Data []byte
	Stat Stat

	parent   *Node
	children map[string]*Node
	queued   bool
}

// StatValue returns a copy of the node's statistics.
func (n *Node) StatValue() Stat { return n.Stat }

// ChildNames returns the current child names in lexicographic order.
func (n *Node) ChildNames() []string {
	names := make([]string, 0, len(n.children))
	for name := range n.children {
		names = append(names, name)
	}
	sort.Strings(names)
	return names
}

var (
	ErrNoNode               = errors.New("zktree: node does not exist")
	ErrNodeExists           = errors.New("zktree: node already exists")
	ErrEphemeralOnEphemeral = errors.New("zktree: ephemeral nodes cannot have children")
	ErrInvalidPath          = errors.New("zktree: invalid path")
	ErrSequenceOverflow     = errors.New("zktree: sequential counter overflow (int32 limit)")
	ErrRootInvalid          = errors.New("zktree: cannot delete root node")
)

const (
	seqWidth = 10
	seqLimit = int64(1) << 31
)

// DataTree is the hierarchical node store with all node-type semantics.
type DataTree struct {
	mu      sync.Mutex
	root    *Node
	zxid    int64
	disp    *dispatcher
	pending []*Node
}

// NewDataTree creates an empty tree rooted at "/".
func NewDataTree() *DataTree {
	root := &Node{
		Path:     "/",
		Type:     Persistent,
		children: make(map[string]*Node),
	}
	root.Stat.Czxid = 1
	root.Stat.Mzxid = 1
	root.Stat.Pzxid = 1
	return &DataTree{
		root: root,
		zxid: 1,
		disp: newDispatcher(),
	}
}

// Zxid returns the most recently allocated transaction id.
func (t *DataTree) Zxid() int64 {
	t.mu.Lock()
	defer t.mu.Unlock()
	return t.zxid
}

func validatePath(p string) error {
	if p == "" || p[0] != '/' {
		return ErrInvalidPath
	}
	if p == "/" {
		return nil
	}
	if path.Clean(p) != p {
		return ErrInvalidPath
	}
	for _, segment := range strings.Split(p[1:], "/") {
		if segment == "" || segment == "." || segment == ".." {
			return ErrInvalidPath
		}
	}
	return nil
}

// Exists reports whether a path currently exists.
func (t *DataTree) Exists(p string) bool {
	if err := validatePath(p); err != nil {
		return false
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	return t.lockedNode(p) != nil
}

func (t *DataTree) lockedNode(p string) *Node {
	if p == "/" {
		return t.root
	}
	cur := t.root
	for _, segment := range strings.Split(p[1:], "/") {
		next := cur.children[segment]
		if next == nil {
			return nil
		}
		cur = next
	}
	return cur
}

// Get returns a detached snapshot of a node together with its statistics.
func (t *DataTree) Get(p string) (*Node, Stat, error) {
	if err := validatePath(p); err != nil {
		return nil, Stat{}, err
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	node := t.lockedNode(p)
	if node == nil {
		return nil, Stat{}, ErrNoNode
	}
	snapshot := *node
	snapshot.children = nil
	snapshot.parent = nil
	if node.Data != nil {
		snapshot.Data = append([]byte(nil), node.Data...)
	}
	return &snapshot, node.Stat, nil
}

// Children returns the child names of a path in lexicographic order.
func (t *DataTree) Children(p string) ([]string, error) {
	if err := validatePath(p); err != nil {
		return nil, err
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	node := t.lockedNode(p)
	if node == nil {
		return nil, ErrNoNode
	}
	return node.ChildNames(), nil
}

// CreateRequest carries the parameters of a Create call.
type CreateRequest struct {
	Path  string
	Type  NodeType
	Data  []byte
	Owner int64 // session id, required for ephemeral types
	Time  int64 // logical clock for ctime/mtime
}

// Create adds a node. For sequential types the requested path's final segment
// is suffixed with a parent-local monotonic 10-digit decimal counter bounded
// by the int32 limit. Ephemeral creation requires a non-zero owner and is
// rejected under an ephemeral parent. The returned path differs from the input
// only for sequential nodes.
func (t *DataTree) Create(req CreateRequest) (string, Stat, Commit, error) {
	if err := validatePath(req.Path); err != nil {
		return "", Stat{}, Commit{}, err
	}
	if req.Type.IsEphemeral() && req.Owner == 0 {
		return "", Stat{}, Commit{}, errors.New("zktree: ephemeral node requires a session owner")
	}

	t.mu.Lock()
	parentPath, name := path.Split(req.Path)
	parentPath = path.Clean(parentPath)
	parent := t.lockedNode(parentPath)
	if parent == nil {
		t.mu.Unlock()
		return "", Stat{}, Commit{}, ErrNoNode
	}
	if parent.Type.IsEphemeral() {
		t.mu.Unlock()
		return "", Stat{}, Commit{}, ErrEphemeralOnEphemeral
	}

	finalName := name
	if req.Type.IsSequential() {
		if int64(parent.Stat.Cversion) >= seqLimit-1 {
			t.mu.Unlock()
			return "", Stat{}, Commit{}, ErrSequenceOverflow
		}
		parent.Stat.Cversion++
		finalName = fmt.Sprintf("%s%0*d", name, seqWidth, parent.Stat.Cversion)
	}
	if _, exists := parent.children[finalName]; exists {
		t.mu.Unlock()
		return "", Stat{}, Commit{}, ErrNodeExists
	}

	t.zxid++
	zxid := t.zxid
	finalPath := path.Join(parentPath, finalName)
	data := append([]byte(nil), req.Data...)
	child := &Node{
		Path:     finalPath,
		Type:     req.Type,
		Data:     data,
		parent:   parent,
		children: make(map[string]*Node),
	}
	child.Stat = Stat{
		Czxid:          zxid,
		Mzxid:          zxid,
		Pzxid:          zxid,
		DataLength:     int32(len(data)),
		EphemeralOwner: ephemeralOwner(req),
		Ctime:          req.Time,
		Mtime:          req.Time,
	}
	parent.children[finalName] = child
	parent.Stat.Pzxid = zxid
	if !req.Type.IsSequential() {
		parent.Stat.Cversion++
	}
	parent.Stat.NumChildren = int32(len(parent.children))

	events := t.buildCreateEventsLocked(parent, child)
	commit := Commit{Zxid: zxid, Events: events}
	stat := child.Stat
	t.mu.Unlock()

	t.disp.dispatch(events)
	return finalPath, stat, commit, nil
}

func ephemeralOwner(req CreateRequest) int64 {
	if req.Type.IsEphemeral() {
		return req.Owner
	}
	return 0
}

// SetData replaces a node's data and bumps its data version.
func (t *DataTree) SetData(p string, data []byte, now int64) (Stat, Commit, error) {
	if err := validatePath(p); err != nil {
		return Stat{}, Commit{}, err
	}
	t.mu.Lock()
	node := t.lockedNode(p)
	if node == nil {
		t.mu.Unlock()
		return Stat{}, Commit{}, ErrNoNode
	}
	t.zxid++
	zxid := t.zxid
	node.Data = append([]byte(nil), data...)
	node.Stat.DataLength = int32(len(node.Data))
	node.Stat.Version++
	node.Stat.Mzxid = zxid
	node.Stat.Mtime = now

	events := t.buildDataEventsLocked(node)
	commit := Commit{Zxid: zxid, Events: events}
	stat := node.Stat
	t.mu.Unlock()

	t.disp.dispatch(events)
	return stat, commit, nil
}

// Delete removes a single leaf node. An emptied container parent is scheduled
// for recycling and drained within the same atomic commit.
func (t *DataTree) Delete(p string, now int64) (Commit, error) {
	if err := validatePath(p); err != nil {
		return Commit{}, err
	}
	if p == "/" {
		return Commit{}, ErrRootInvalid
	}
	t.mu.Lock()
	node := t.lockedNode(p)
	if node == nil {
		t.mu.Unlock()
		return Commit{}, ErrNoNode
	}
	if len(node.children) > 0 {
		t.mu.Unlock()
		return Commit{}, errors.New("zktree: node has children")
	}

	events := t.removeNodeLocked(node)
	events = append(events, t.drainContainersLocked()...)
	commit := Commit{Zxid: t.zxid, Events: events}
	t.mu.Unlock()

	t.disp.dispatch(events)
	return commit, nil
}

// removeNodeLocked detaches node from its parent, allocates the deletion zxid,
// collects watcher events, and enqueues an emptied container parent.
func (t *DataTree) removeNodeLocked(node *Node) []Event {
	parent := node.parent
	name := baseName(node.Path)
	t.zxid++
	zxid := t.zxid

	delete(parent.children, name)
	parent.Stat.Pzxid = zxid
	parent.Stat.Cversion++
	parent.Stat.NumChildren = int32(len(parent.children))

	node.parent = nil
	events := t.buildDeleteEventsLocked(node, parent, zxid)

	if parent.Type == Container && parent != t.root && len(parent.children) == 0 {
		t.enqueueContainerLocked(parent)
	}
	return events
}

func baseName(p string) string {
	idx := strings.LastIndex(p, "/")
	return p[idx+1:]
}

func (t *DataTree) enqueueContainerLocked(node *Node) {
	if node.queued {
		return
	}
	node.queued = true
	t.pending = append(t.pending, node)
}

// drainContainersLocked recycles every queued container that is still empty.
// A container that gained a child while queued is skipped. Recycling a
// container can empty its own container parent, cascading in queue order.
func (t *DataTree) drainContainersLocked() []Event {
	var events []Event
	for len(t.pending) > 0 {
		node := t.pending[0]
		t.pending = t.pending[1:]
		node.queued = false
		if node == t.root || node.parent == nil {
			continue
		}
		if node.Type != Container || len(node.children) > 0 {
			continue
		}
		events = append(events, t.removeNodeLocked(node)...)
	}
	return events
}

// PendingContainers reports how many containers are queued for cleanup.
func (t *DataTree) PendingContainers() int {
	t.mu.Lock()
	defer t.mu.Unlock()
	return len(t.pending)
}

// EnqueueContainerIfEmpty marks an empty container for recycling and
// immediately drains the queue. It models the maintenance path where an
// embedded server periodically sweeps candidate containers; containers that
// gained children while queued are safely skipped.
func (t *DataTree) EnqueueContainerIfEmpty(path string) error {
	if err := validatePath(path); err != nil {
		return err
	}
	t.mu.Lock()
	node := t.lockedNode(path)
	if node == nil {
		t.mu.Unlock()
		return ErrNoNode
	}
	if node.Type != Container {
		t.mu.Unlock()
		return errors.New("zktree: path is not a container")
	}
	var events []Event
	if len(node.children) == 0 {
		t.enqueueContainerLocked(node)
	}
	events = t.drainContainersLocked()
	t.mu.Unlock()
	t.disp.dispatch(events)
	return nil
}

// EphemeralPaths returns all paths owned by session id, sorted by creation
// zxid so session expiry can process cascading deletes deterministically.
func (t *DataTree) EphemeralPaths(owner int64) []string {
	t.mu.Lock()
	defer t.mu.Unlock()
	var nodes []*Node
	t.collectEphemeralLocked(t.root, owner, &nodes)
	sort.Slice(nodes, func(i, j int) bool {
		if nodes[i].Stat.Czxid != nodes[j].Stat.Czxid {
			return nodes[i].Stat.Czxid < nodes[j].Stat.Czxid
		}
		return nodes[i].Path < nodes[j].Path
	})
	paths := make([]string, len(nodes))
	for i, node := range nodes {
		paths[i] = node.Path
	}
	return paths
}

func (t *DataTree) collectEphemeralLocked(node *Node, owner int64, out *[]*Node) {
	if node.Stat.EphemeralOwner == owner {
		*out = append(*out, node)
		return
	}
	for _, child := range node.children {
		t.collectEphemeralLocked(child, owner, out)
	}
}

func (t *DataTree) collectEphemeralsLocked(node *Node, owners map[int64]struct{}, out *[]*Node) {
	if _, ok := owners[node.Stat.EphemeralOwner]; ok && node != t.root {
		*out = append(*out, node)
		return
	}
	for _, child := range node.children {
		t.collectEphemeralsLocked(child, owners, out)
	}
}

// KillSessions atomically removes every ephemeral node owned by the given
// sessions. All nodes are deleted in one global creation-zxid order, each
// deletion allocates a fresh zxid, and emptied containers are recycled before
// the single commit is returned. The returned Commit carries every event in
// deterministic zxid order; callers dispatch it once via Dispatcher().
func (t *DataTree) KillSessions(sessionIDs []int64) Commit {
	t.mu.Lock()
	defer t.mu.Unlock()

	owners := make(map[int64]struct{}, len(sessionIDs))
	for _, id := range sessionIDs {
		owners[id] = struct{}{}
	}
	var victims []*Node
	t.collectEphemeralsLocked(t.root, owners, &victims)
	sort.Slice(victims, func(i, j int) bool {
		if victims[i].Stat.Czxid != victims[j].Stat.Czxid {
			return victims[i].Stat.Czxid < victims[j].Stat.Czxid
		}
		return victims[i].Path < victims[j].Path
	})

	var events []Event
	for _, victim := range victims {
		events = append(events, t.removeNodeLocked(victim)...)
	}
	events = append(events, t.drainContainersLocked()...)
	return Commit{Zxid: t.zxid, Events: events}
}

// Dispatcher exposes the watcher event dispatcher for manual commit dispatch
// (used by Engine after multi-step operations such as session expiry).
func (t *DataTree) Dispatcher() *dispatcher { return t.disp }

func (t *DataTree) buildCreateEventsLocked(parent, child *Node) []Event {
	return t.disp.buildCreateEventsLocked(parent, child, t.zxid)
}

func (t *DataTree) buildDataEventsLocked(node *Node) []Event {
	return t.disp.buildDataEventsLocked(node, t.zxid)
}

func (t *DataTree) buildDeleteEventsLocked(node, parent *Node, zxid int64) []Event {
	return t.disp.buildDeleteEventsLocked(node, parent, zxid)
}
