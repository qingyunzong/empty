package zktree

import "sync"

// Engine is the embeddable coordination kernel. It composes a
// SessionTracker with a DataTree and serializes cross-component operations
// (session lifecycle plus the resulting ephemeral-node cascades) so that
// heartbeats, reconnects and expiries never race on node ownership.
type Engine struct {
	mu       sync.RWMutex
	sessions *SessionTracker
	tree     *DataTree
}

// NewEngine builds an engine from an existing tracker and tree.
func NewEngine(tracker *SessionTracker, tree *DataTree) *Engine {
	if tracker == nil || tree == nil {
		panic("zktree: NewEngine requires non-nil tracker and tree")
	}
	return &Engine{sessions: tracker, tree: tree}
}

// Sessions exposes the underlying session tracker.
func (e *Engine) Sessions() *SessionTracker { return e.sessions }

// Tree exposes the underlying data tree.
func (e *Engine) Tree() *DataTree { return e.tree }

// CreateSession negotiates and registers a new session.
func (e *Engine) CreateSession(id, requestedTimeout, now int64) (timeout, deadline int64, err error) {
	e.mu.RLock()
	defer e.mu.RUnlock()
	return e.sessions.CreateSession(id, requestedTimeout, now)
}

// TouchSession renews a session in O(1).
func (e *Engine) TouchSession(id, now int64) (int64, error) {
	e.mu.RLock()
	defer e.mu.RUnlock()
	return e.sessions.TouchSession(id, now)
}

// CloseSession removes a live session and atomically deletes every ephemeral
// node it owned, recycling emptied containers and dispatching all events as a
// single ordered commit.
func (e *Engine) CloseSession(id int64) (Commit, error) {
	e.mu.Lock()
	defer e.mu.Unlock()

	if err := e.sessions.RemoveSession(id); err != nil {
		return Commit{}, err
	}
	commit := e.tree.KillSessions([]int64{id})
	e.tree.Dispatcher().dispatch(commit.Events)
	return commit, nil
}

// Reconnect renews a session before its timeout without touching any of its
// ephemeral nodes, returning the paths the client still owns.
func (e *Engine) Reconnect(id, now int64) (deadline int64, ephemeral []string, err error) {
	e.mu.Lock()
	defer e.mu.Unlock()

	deadline, err = e.sessions.Reconnect(id, now)
	if err != nil {
		return 0, nil, err
	}
	return deadline, e.tree.EphemeralPaths(id), nil
}

// ExpireSessions expires every bucket whose deadline is at or before now.
// Expired sessions are removed first and then cleaned up in a single tree
// commit, so the whole cascade (NodeDeleted / NodeChildrenChanged, container
// recycling) is committed and notified atomically in zxid order.
func (e *Engine) ExpireSessions(now int64) (expired []int64, commit Commit) {
	e.mu.Lock()
	defer e.mu.Unlock()

	expired = e.sessions.Expire(now)
	if len(expired) == 0 {
		return nil, Commit{}
	}
	commit = e.tree.KillSessions(expired)
	e.tree.Dispatcher().dispatch(commit.Events)
	return expired, commit
}

// CreateNode validates ephemeral ownership against live sessions and forwards
// the request to the tree.
func (e *Engine) CreateNode(req CreateRequest) (string, Stat, Commit, error) {
	e.mu.RLock()
	defer e.mu.RUnlock()

	if req.Type.IsEphemeral() && !e.sessions.CheckSession(req.Owner) {
		return "", Stat{}, Commit{}, ErrNoSession
	}
	return e.tree.Create(req)
}

// SetNodeData replaces node data.
func (e *Engine) SetNodeData(path string, data []byte, now int64) (Stat, Commit, error) {
	e.mu.RLock()
	defer e.mu.RUnlock()
	return e.tree.SetData(path, data, now)
}

// DeleteNode deletes a leaf node and drains any recycled containers.
func (e *Engine) DeleteNode(path string, now int64) (Commit, error) {
	e.mu.RLock()
	defer e.mu.RUnlock()
	return e.tree.Delete(path, now)
}

// WatchOneTime registers an exactly-once watcher.
func (e *Engine) WatchOneTime(path string, w Watcher) (uint64, error) {
	return e.tree.Dispatcher().AddOneTime(path, w)
}

// WatchPersistentRecursive registers a persistent recursive watcher.
func (e *Engine) WatchPersistentRecursive(path string, w Watcher) (uint64, error) {
	return e.tree.Dispatcher().AddRecursive(path, w)
}

// CancelWatch removes a watcher registration.
func (e *Engine) CancelWatch(id uint64) bool {
	return e.tree.Dispatcher().Remove(id)
}
