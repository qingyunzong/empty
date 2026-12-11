package rdm

import "sync"

// Collector 是测试与简单集成场景使用的帧收集器。
// 它本身是并发安全的，可直接作为 NewDecoder 的 handler 使用。
type Collector struct {
	mu     sync.Mutex
	frames []Frame
}

// Handle 实现 FrameHandler。
func (c *Collector) Handle(f Frame) {
	c.mu.Lock()
	c.frames = append(c.frames, f)
	c.mu.Unlock()
}

// Frames 返回已收集帧的快照副本。
func (c *Collector) Frames() []Frame {
	c.mu.Lock()
	defer c.mu.Unlock()
	out := make([]Frame, len(c.frames))
	copy(out, c.frames)
	return out
}

// Len 返回已收集的帧数量。
func (c *Collector) Len() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.frames)
}

// Reset 清空已收集的帧。
func (c *Collector) Reset() {
	c.mu.Lock()
	c.frames = nil
	c.mu.Unlock()
}
