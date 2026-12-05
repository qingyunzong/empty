package merkleclock

import (
	"context"
	"errors"
	"math/rand"
	"sync"
	"time"
)

// ErrPeerUnreachable 在对端不存在或链路被分区阻断时由内存 Mesh 返回。
var ErrPeerUnreachable = errors.New("merkleclock: peer unreachable (partitioned)")

// Mesh 是进程内的点对点传输总线，供嵌入式部署与测试使用。
// 支持双向链路分区（模拟长期网络分区）与可选投递抖动（模拟乱序到达）。
type Mesh struct {
	mu      sync.Mutex
	nodes   map[PeerID]*meshTransport
	blocked map[[2]PeerID]bool
	rng     *rand.Rand
	jitter  time.Duration
}

// NewMesh 创建空的内存传输总线。
func NewMesh() *Mesh {
	return &Mesh{
		nodes:   make(map[PeerID]*meshTransport),
		blocked: make(map[[2]PeerID]bool),
		rng:     rand.New(rand.NewSource(1)),
	}
}

// SetJitter 设置每条消息投递前的随机延迟上限，用于制造乱序交付；
// 传 0 关闭抖动。seed 固定随机序列以便测试复现。
func (m *Mesh) SetJitter(maxDelay time.Duration, seed int64) {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.jitter = maxDelay
	m.rng = rand.New(rand.NewSource(seed))
}

// Transport 在总线上注册（或返回既有）节点的传输端点。
func (m *Mesh) Transport(id PeerID) Transport {
	m.mu.Lock()
	defer m.mu.Unlock()
	if t, ok := m.nodes[id]; ok {
		return t
	}
	t := &meshTransport{id: id, mesh: m}
	m.nodes[id] = t
	return t
}

// Block 在两个节点之间建立双向分区。
func (m *Mesh) Block(a, b PeerID) {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.blocked[blockKey(a, b)] = true
}

// Unblock 解除两个节点之间的分区。
func (m *Mesh) Unblock(a, b PeerID) {
	m.mu.Lock()
	defer m.mu.Unlock()
	delete(m.blocked, blockKey(a, b))
}

// IsBlocked 报告两节点当前是否处于分区状态。
func (m *Mesh) IsBlocked(a, b PeerID) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.blocked[blockKey(a, b)]
}

func blockKey(a, b PeerID) [2]PeerID {
	if a > b {
		a, b = b, a
	}
	return [2]PeerID{a, b}
}

type meshTransport struct {
	id      PeerID
	mesh    *Mesh
	handler func(Message)
	mu      sync.RWMutex
}

func (t *meshTransport) ID() PeerID { return t.id }

func (t *meshTransport) Peers() []PeerID {
	t.mesh.mu.Lock()
	defer t.mesh.mu.Unlock()
	var out []PeerID
	for id := range t.mesh.nodes {
		if id != t.id && !t.mesh.blocked[blockKey(t.id, id)] {
			out = append(out, id)
		}
	}
	return out
}

func (t *meshTransport) SetHandler(h func(Message)) {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.handler = h
}

func (t *meshTransport) Send(ctx context.Context, to PeerID, msg Message) error {
	t.mesh.mu.Lock()
	target, ok := t.mesh.nodes[to]
	if !ok || t.mesh.blocked[blockKey(t.id, to)] {
		t.mesh.mu.Unlock()
		return ErrPeerUnreachable
	}
	delay := time.Duration(0)
	if t.mesh.jitter > 0 {
		delay = time.Duration(t.mesh.rng.Int63n(int64(t.mesh.jitter)))
	}
	t.mesh.mu.Unlock()

	target.mu.RLock()
	handler := target.handler
	target.mu.RUnlock()
	if handler == nil {
		return ErrPeerUnreachable
	}
	// 每条消息独立 goroutine 投递，配合抖动自然产生乱序，
	// 同时避免慢对端阻塞发送方的反熵循环。
	go func() {
		if delay > 0 {
			select {
			case <-time.After(delay):
			case <-ctx.Done():
				return
			}
		}
		handler(msg)
	}()
	return nil
}
