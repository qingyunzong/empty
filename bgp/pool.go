package bgp

import "sync"

// BufferPool reuses BGP frame buffers.  Buffers larger than maxRetain are
// not retained so an unusual large PDU cannot pin memory in the pool.
type BufferPool struct {
	pool      sync.Pool
	maxRetain int
}

// NewBufferPool creates a pool suitable for BGP frames up to MaxMessageSize.
func NewBufferPool() *BufferPool {
	return &BufferPool{maxRetain: MaxMessageSize}
}

// Get returns a buffer with length n and at least n capacity.
func (p *BufferPool) Get(n int) []byte {
	if p == nil {
		return make([]byte, n)
	}
	if n < 0 {
		n = 0
	}
	if value := p.pool.Get(); value != nil {
		if buf, ok := value.([]byte); ok && cap(buf) >= n {
			return buf[:n]
		}
	}
	return make([]byte, n)
}

// Put returns a buffer to the pool.
func (p *BufferPool) Put(buf []byte) {
	if p == nil || buf == nil {
		return
	}
	if cap(buf) > p.maxRetain {
		return
	}
	p.pool.Put(buf[:cap(buf)])
}

// DefaultBufferPool is the package-wide pool used by StreamDecoder unless
// another pool is configured.
var DefaultBufferPool = NewBufferPool()
