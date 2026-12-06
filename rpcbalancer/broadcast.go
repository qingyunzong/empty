package rpcbalancer

import "sync"

// Broadcast wakes every currently registered Pick waiter after a Picker swap.
type Broadcast struct {
	mu          sync.Mutex
	subscribers map[chan struct{}]struct{}
}

// NewBroadcast creates a broadcast hub.
func NewBroadcast() *Broadcast {
	return &Broadcast{subscribers: make(map[chan struct{}]struct{})}
}

// Subscribe returns a wake channel and an unsubscribe function.
func (b *Broadcast) Subscribe() (<-chan struct{}, func()) {
	channel := make(chan struct{})
	b.mu.Lock()
	b.subscribers[channel] = struct{}{}
	b.mu.Unlock()

	unsubscribe := func() {
		b.mu.Lock()
		delete(b.subscribers, channel)
		b.mu.Unlock()
	}
	return channel, unsubscribe
}

// Notify closes and removes all current subscriber channels.
func (b *Broadcast) Notify() {
	b.mu.Lock()
	subscribers := b.subscribers
	b.subscribers = make(map[chan struct{}]struct{})
	b.mu.Unlock()

	for channel := range subscribers {
		close(channel)
	}
}
