package checkpipe

import (
	"context"
	"errors"
	"sync"
)

var ErrClosed = errors.New("checkpipe: channel closed")

type Channel[T any] struct {
	queue     *Queue[T]
	closed    chan struct{}
	closeOnce sync.Once
	wake      chan struct{}
}

func NewChannel[T any](capacity int) *Channel[T] {
	return &Channel[T]{
		queue:  NewQueue[T](capacity),
		closed: make(chan struct{}),
		wake:   make(chan struct{}, 1),
	}
}

func (c *Channel[T]) Queue() *Queue[T] {
	return c.queue
}

func (c *Channel[T]) Len() int {
	return c.queue.Len()
}

func (c *Channel[T]) IsClosed() bool {
	select {
	case <-c.closed:
		return true
	default:
		return false
	}
}

func (c *Channel[T]) TrySend(value T) bool {
	if c.IsClosed() {
		return false
	}
	if !c.queue.TryEnqueue(value) {
		return false
	}
	c.notify()
	return true
}

func (c *Channel[T]) Send(ctx context.Context, value T) error {
	if ctx == nil {
		ctx = context.Background()
	}

	for {
		if c.IsClosed() {
			return ErrClosed
		}
		if c.queue.TryEnqueue(value) {
			c.notify()
			return nil
		}

		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-c.wake:
		case <-c.closed:
			return ErrClosed
		}
	}
}

func (c *Channel[T]) TryRecv() (T, bool) {
	value, ok := c.queue.TryDequeue()
	if ok {
		c.notify()
	}
	return value, ok
}

func (c *Channel[T]) Recv(ctx context.Context) (T, error) {
	var zero T
	if ctx == nil {
		ctx = context.Background()
	}

	for {
		if value, ok := c.queue.TryDequeue(); ok {
			c.notify()
			return value, nil
		}
		if c.IsClosed() {
			return zero, ErrClosed
		}

		select {
		case <-ctx.Done():
			return zero, ctx.Err()
		case <-c.wake:
		case <-c.closed:
		}
	}
}

func (c *Channel[T]) Close() error {
	c.closeOnce.Do(func() {
		close(c.closed)
		c.notify()
	})
	return nil
}

func (c *Channel[T]) notify() {
	select {
	case c.wake <- struct{}{}:
	default:
	}
}
