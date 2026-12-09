package checkpipe

import (
	"runtime"
	"sync/atomic"
)

type queueSlot[T any] struct {
	sequence atomic.Uint64
	value    T
}

type Queue[T any] struct {
	head  atomic.Uint64
	tail  atomic.Uint64
	mask  uint64
	slots []queueSlot[T]
}

func NewQueue[T any](capacity int) *Queue[T] {
	if capacity < 2 {
		capacity = 2
	}
	size := uint64(1)
	for size < uint64(capacity) {
		size <<= 1
	}

	queue := &Queue[T]{
		mask:  size - 1,
		slots: make([]queueSlot[T], size),
	}
	for index := range queue.slots {
		queue.slots[index].sequence.Store(uint64(index))
	}
	return queue
}

func (q *Queue[T]) Capacity() int {
	return len(q.slots)
}

func (q *Queue[T]) Len() int {
	return int(q.tail.Load() - q.head.Load())
}

func (q *Queue[T]) TryEnqueue(value T) bool {
	for {
		position := q.tail.Load()
		slot := &q.slots[position&q.mask]
		sequence := slot.sequence.Load()
		distance := int64(sequence) - int64(position)

		if distance == 0 {
			if q.tail.CompareAndSwap(position, position+1) {
				slot.value = value
				slot.sequence.Store(position + 1)
				return true
			}
			continue
		}
		if distance < 0 {
			return false
		}
		runtime.Gosched()
	}
}

func (q *Queue[T]) TryDequeue() (T, bool) {
	var zero T

	for {
		position := q.head.Load()
		slot := &q.slots[position&q.mask]
		sequence := slot.sequence.Load()
		distance := int64(sequence) - int64(position+1)

		if distance == 0 {
			if q.head.CompareAndSwap(position, position+1) {
				value := slot.value
				slot.value = zero
				slot.sequence.Store(position + uint64(len(q.slots)))
				return value, true
			}
			continue
		}
		if distance < 0 {
			return zero, false
		}
		runtime.Gosched()
	}
}
