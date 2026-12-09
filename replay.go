package openvpnframe

import "sync"

// DefaultReplayWindowSize is the default sliding bitmap capacity (64
// Packet-IDs), matching the conventional OpenVPN replay window granularity.
const DefaultReplayWindowSize = 64

// ReplayWindow is a concurrency-safe sliding bitmap replay detector for the
// outer uint32 Packet-ID sequence. Bit k records whether the ID
// max-k has already been accepted. It is safe for concurrent use; the
// zero value is not usable — construct with NewReplayWindow.
type ReplayWindow struct {
	mu      sync.Mutex
	size    int
	mask    uint64
	max     uint32
	bits    uint64
	started bool
}

// NewReplayWindow creates a window covering the most recent size IDs. Size is
// clamped to [1, 64] because the bitmap is a single machine word; a non
// positive size selects DefaultReplayWindowSize.
func NewReplayWindow(size int) *ReplayWindow {
	if size <= 0 || size > 64 {
		size = DefaultReplayWindowSize
	}
	var mask uint64
	if size == 64 {
		mask = ^uint64(0)
	} else {
		mask = (uint64(1) << size) - 1
	}
	return &ReplayWindow{size: size, mask: mask}
}

// Accept records id and reports true when it is fresh and within the window.
// It returns false for an exact replay, for an ID already seen in the window,
// or for an ID older than the window. The uint32 sequence is treated with
// wrap-around semantics so a 2^32 rollover does not dead-lock the detector.
func (w *ReplayWindow) Accept(id uint32) bool {
	w.mu.Lock()
	defer w.mu.Unlock()

	if !w.started {
		w.started = true
		w.max = id
		w.bits = 1 // bit 0 = max
		return true
	}

	// Wrap-aware signed distance from the current maximum.
	distance := int32(id - w.max)
	if distance > 0 {
		advance := uint32(distance)
		if advance >= uint32(w.size) {
			// Every previously tracked ID falls out of the window.
			w.bits = 1
		} else {
			w.bits = (w.bits << advance) & w.mask
			w.bits |= 1 // the new maximum occupies bit 0
		}
		w.max = id
		return true
	}

	back := uint32(-distance) // distance <= 0; 0 means id == max
	if back >= uint32(w.size) {
		return false
	}
	bit := uint64(1) << back
	if w.bits&bit != 0 {
		return false
	}
	w.bits |= bit
	return true
}

// Check is an alias for Accept.
func (w *ReplayWindow) Check(id uint32) bool { return w.Accept(id) }

// Reset clears all recorded state. Call it when a tunnel session is
// re-established and the Packet-ID space restarts.
func (w *ReplayWindow) Reset() {
	w.mu.Lock()
	w.started = false
	w.max = 0
	w.bits = 0
	w.mu.Unlock()
}

// Max returns the highest accepted sequence number.
func (w *ReplayWindow) Max() uint32 {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.max
}

// Size returns the configured window capacity.
func (w *ReplayWindow) Size() int { return w.size }

// ReplayRegistry maintains one ReplayWindow per tunnel/session key, which is
// the shape a multi-tunnel bypass engine needs. All methods are safe for
// concurrent use.
type ReplayRegistry struct {
	mu      sync.RWMutex
	size    int
	windows map[string]*ReplayWindow
}

// NewReplayRegistry creates a registry whose per-session windows use size
// (clamped as in NewReplayWindow).
func NewReplayRegistry(size int) *ReplayRegistry {
	return &ReplayRegistry{size: size, windows: make(map[string]*ReplayWindow)}
}

// Accept applies the session-keyed replay window to id, lazily creating the
// window on first sight.
func (r *ReplayRegistry) Accept(key string, id uint32) bool {
	r.mu.RLock()
	w := r.windows[key]
	r.mu.RUnlock()
	if w != nil {
		return w.Accept(id)
	}

	r.mu.Lock()
	defer r.mu.Unlock()
	w = r.windows[key]
	if w == nil {
		w = NewReplayWindow(r.size)
		r.windows[key] = w
	}
	return w.Accept(id)
}

// Reset drops the window for one session key.
func (r *ReplayRegistry) Reset(key string) {
	r.mu.Lock()
	delete(r.windows, key)
	r.mu.Unlock()
}

// Len returns the number of tracked session windows.
func (r *ReplayRegistry) Len() int {
	r.mu.RLock()
	defer r.mu.RUnlock()
	return len(r.windows)
}

// SessionKey builds a stable binary-safe map key from the local and remote
// 8-byte session identifiers of a control frame.
func SessionKey(local, remote SessionID) string {
	key := make([]byte, 0, SessionIDSize*2)
	key = append(key, local[:]...)
	key = append(key, remote[:]...)
	return string(key)
}
