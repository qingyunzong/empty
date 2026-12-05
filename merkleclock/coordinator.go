package merkleclock

import (
	"context"
	"sync"
	"time"
)

const (
	// DefaultAnnounceInterval 是周期性 Heads 反熵广播间隔。
	DefaultAnnounceInterval = 200 * time.Millisecond
	// DefaultWantTimeout 是单个 Want 请求的在途超时，超时后换路重试。
	DefaultWantTimeout = 500 * time.Millisecond
	// DefaultMaxWantsPerRound 限制每轮补拉的请求数量，构成有界 BFS 的洪泛闸门。
	DefaultMaxWantsPerRound = 256
	// DefaultMaxAttempts 是单个 CID 的最大请求尝试次数，超出即放弃并计数。
	DefaultMaxAttempts = 8
)

// DeliverFunc 是上层应用的事件交付回调。
// 回调严格按确定性拓扑序（高度优先、同高度按 CID 字典序）触发，
// 且每个事件在节点生命周期内恰好触发一次。实现应快速、非阻塞、不抛 panic。
type DeliverFunc func(ev *Event)

// CoordinatorConfig 配置反熵协调器，零值字段由 NewCoordinator 填充默认值。
type CoordinatorConfig struct {
	Store            *Store
	Transport        Transport
	Deliver          DeliverFunc
	AnnounceInterval time.Duration
	WantTimeout      time.Duration
	MaxWantsPerRound int
	MaxAttempts      int
}

// CoordinatorStats 暴露协调器内部的补拉与交付计数。
type CoordinatorStats struct {
	QueueDepth    int
	Inflight      int
	WantDrops     int64
	DeliverPanics int64
}

// Coordinator 在 Store 与 Transport 之上驱动反熵头交换和最小缺失子图补拉。
type Coordinator struct {
	store     *Store
	transport Transport
	deliver   DeliverFunc

	announceInterval time.Duration
	wantTimeout      time.Duration
	maxWantsPerRound int
	maxAttempts      int

	mu        sync.Mutex
	queue     []CID
	queued    map[CID]struct{}
	inflight  map[CID]time.Time
	attempts  map[CID]int
	cursor    int
	wantDrops int64
	panics    int64

	kick    chan struct{}
	ctx     context.Context
	cancel  context.CancelFunc
	wg      sync.WaitGroup
	started bool
}

// NewCoordinator 创建协调器但不启动后台循环。
func NewCoordinator(cfg CoordinatorConfig) *Coordinator {
	if cfg.Store == nil || cfg.Transport == nil {
		panic("merkleclock: Store and Transport are required")
	}
	if cfg.AnnounceInterval <= 0 {
		cfg.AnnounceInterval = DefaultAnnounceInterval
	}
	if cfg.WantTimeout <= 0 {
		cfg.WantTimeout = DefaultWantTimeout
	}
	if cfg.MaxWantsPerRound <= 0 {
		cfg.MaxWantsPerRound = DefaultMaxWantsPerRound
	}
	if cfg.MaxAttempts <= 0 {
		cfg.MaxAttempts = DefaultMaxAttempts
	}
	return &Coordinator{
		store:            cfg.Store,
		transport:        cfg.Transport,
		deliver:          cfg.Deliver,
		announceInterval: cfg.AnnounceInterval,
		wantTimeout:      cfg.WantTimeout,
		maxWantsPerRound: cfg.MaxWantsPerRound,
		maxAttempts:      cfg.MaxAttempts,
		queued:           make(map[CID]struct{}),
		inflight:         make(map[CID]time.Time),
		attempts:         make(map[CID]int),
		kick:             make(chan struct{}, 1),
	}
}

// Store 返回底层 DAG 存储。
func (c *Coordinator) Store() *Store { return c.store }

// Start 注册传输处理器并启动反熵循环，启动时立即广播一次 Heads。
func (c *Coordinator) Start(ctx context.Context) {
	c.mu.Lock()
	if c.started {
		c.mu.Unlock()
		return
	}
	c.ctx, c.cancel = context.WithCancel(ctx)
	c.started = true
	c.mu.Unlock()

	c.transport.SetHandler(c.HandleMessage)
	c.wg.Add(1)
	go c.loop()
	c.Announce(c.ctx)
}

// Stop 优雅停止后台循环。
func (c *Coordinator) Stop() {
	c.mu.Lock()
	if !c.started {
		c.mu.Unlock()
		return
	}
	cancel := c.cancel
	c.mu.Unlock()
	cancel()
	c.wg.Wait()
}

func (c *Coordinator) loop() {
	defer c.wg.Done()
	ticker := time.NewTicker(c.announceInterval)
	defer ticker.Stop()
	for {
		select {
		case <-c.ctx.Done():
			return
		case <-ticker.C:
			c.Announce(c.ctx)
			c.processWants()
		case <-c.kick:
			c.processWants()
		}
	}
}

// signalKick 非阻塞地唤醒补拉循环。
func (c *Coordinator) signalKick() {
	select {
	case c.kick <- struct{}{}:
	default:
	}
}

// AddLocal 执行一次本地状态变更写入，并立即唤醒补拉循环以传播新 Heads。
func (c *Coordinator) AddLocal(payload []byte) (*Event, error) {
	headsBefore := c.store.Heads()
	ev, err := c.store.LocalAdd(payload)
	if err != nil {
		return nil, err
	}
	// 本地事件与远端事件走同一条交付路径，保证上层回调恰好一次；
	// 幂等重写命中既有事件时 Heads 不变，不重复交付。
	if newHeads := c.store.Heads(); len(headsBefore) == 0 || !sameCIDSlice(newHeads, headsBefore) {
		c.safeDeliver(ev)
	}
	c.signalKick()
	return ev, nil
}

func sameCIDSlice(a, b []CID) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

// Announce 向所有当前可达对端广播本地 Heads。
func (c *Coordinator) Announce(ctx context.Context) {
	heads := c.store.Heads()
	if len(heads) == 0 {
		return
	}
	msg := Message{Kind: MsgAnnounce, From: c.transport.ID(), Heads: heads}
	for _, peer := range c.transport.Peers() {
		_ = c.transport.Send(ctx, peer, msg)
	}
}

// HandleMessage 是 Transport 回调，处理三类协议消息。
func (c *Coordinator) HandleMessage(msg Message) {
	switch msg.Kind {
	case MsgAnnounce:
		for _, cid := range msg.Heads {
			if cid.Valid() != nil {
				continue
			}
			if c.store.Knows(cid) {
				continue
			}
			c.enqueueWant(cid)
		}
	case MsgWant:
		if msg.WantCID.Valid() != nil {
			return
		}
		// 修剪墓碑与未知 CID 没有事件体可返回，请求方超时换路。
		if ev, ok := c.store.Event(msg.WantCID); ok {
			reply := Message{
				Kind:  MsgEvent,
				From:  c.transport.ID(),
				To:    msg.From,
				Event: ev.Wire(),
			}
			_ = c.transport.Send(c.ctx, msg.From, reply)
		}
	case MsgEvent:
		wire := msg.Event
		delivered, reason := c.store.IngestWire(wire)
		if reason != "" {
			return // 伪造/损坏事件已被存储层拦截并计数
		}
		c.completeWant(wire.DeclaredCID)
		for _, ev := range delivered {
			c.safeDeliver(ev)
		}
		// BFS 扩展：无论该事件已交付还是进入隔离区，都继续补拉其缺失祖先。
		for _, p := range canonicalParents(wire.Parents) {
			if p.Valid() != nil || c.store.Knows(p) {
				continue
			}
			c.enqueueWant(p)
		}
		if len(delivered) > 0 {
			c.signalKick()
		}
	}
}

// safeDeliver 在隔离边界之外调用上层回调，并兜底捕获回调 panic，
// 保证单个应用故障不会拖垮反熵循环。
func (c *Coordinator) safeDeliver(ev *Event) {
	if c.deliver == nil {
		return
	}
	defer func() {
		if r := recover(); r != nil {
			c.mu.Lock()
			c.panics++
			c.mu.Unlock()
		}
	}()
	c.deliver(ev)
}

func (c *Coordinator) enqueueWant(cid CID) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if _, ok := c.queued[cid]; ok {
		return
	}
	if _, ok := c.inflight[cid]; ok {
		return
	}
	c.queued[cid] = struct{}{}
	c.queue = append(c.queue, cid)
	c.signalKick()
}

// completeWant 在事件实体已到达（交付或进入隔离区）后清理补拉跟踪状态。
func (c *Coordinator) completeWant(cid CID) {
	c.mu.Lock()
	defer c.mu.Unlock()
	delete(c.inflight, cid)
	delete(c.queued, cid)
	delete(c.attempts, cid)
	if len(c.queue) == 0 {
		return
	}
	kept := c.queue[:0]
	for _, item := range c.queue {
		if item != cid {
			kept = append(kept, item)
		}
	}
	c.queue = kept
}

// processWants 先回收超时在途请求，再以有界批次按 FIFO 发出 BFS Want。
func (c *Coordinator) processWants() {
	now := time.Now()

	c.mu.Lock()
	for cid, sentAt := range c.inflight {
		if now.Sub(sentAt) <= c.wantTimeout {
			continue
		}
		delete(c.inflight, cid)
		if _, ok := c.queued[cid]; !ok {
			c.queued[cid] = struct{}{}
			c.queue = append(c.queue, cid)
		}
	}
	var batch []CID
	for len(c.queue) > 0 && len(batch) < c.maxWantsPerRound {
		cid := c.queue[0]
		c.queue = c.queue[1:]
		delete(c.queued, cid)
		if _, busy := c.inflight[cid]; busy {
			continue
		}
		batch = append(batch, cid)
	}
	c.mu.Unlock()

	for _, cid := range batch {
		c.tryFetch(cid, now)
	}
}

func (c *Coordinator) tryFetch(cid CID, now time.Time) {
	peers := c.transport.Peers()
	sent := false
	if len(peers) > 0 {
		c.mu.Lock()
		start := c.cursor % len(peers)
		c.cursor = (c.cursor + 1) % len(peers)
		c.mu.Unlock()

		for offset := 0; offset < len(peers); offset++ {
			peer := peers[(start+offset)%len(peers)]
			req := Message{Kind: MsgWant, From: c.transport.ID(), To: peer, WantCID: cid}
			if err := c.transport.Send(c.ctx, peer, req); err == nil {
				sent = true
				break
			}
		}
	}

	c.mu.Lock()
	defer c.mu.Unlock()
	c.attempts[cid]++
	if sent {
		c.inflight[cid] = now
		return
	}
	if c.attempts[cid] >= c.maxAttempts {
		// 所有可达对端都无法提供该 CID：有界放弃，避免无限重试压垮边缘节点。
		delete(c.attempts, cid)
		delete(c.inflight, cid)
		c.wantDrops++
		return
	}
	if _, ok := c.queued[cid]; !ok {
		c.queued[cid] = struct{}{}
		c.queue = append(c.queue, cid)
	}
}

// Stats 返回协调器内部计数快照。
func (c *Coordinator) Stats() CoordinatorStats {
	c.mu.Lock()
	defer c.mu.Unlock()
	return CoordinatorStats{
		QueueDepth:    len(c.queue),
		Inflight:      len(c.inflight),
		WantDrops:     c.wantDrops,
		DeliverPanics: c.panics,
	}
}
