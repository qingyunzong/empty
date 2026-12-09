package chblock

import (
	"math"
	"unsafe"
)

// budget tracks live logical memory charged to one block decode.
type budget struct {
	limit int64
	used  int64
}

func newBudget(limit int64) *budget {
	if limit <= 0 {
		limit = defaultMemoryBudget
	}
	return &budget{limit: limit}
}

func (b *budget) charge(n int64) error {
	if n < 0 {
		return ErrBudgetExceeded
	}
	if b.used > math.MaxInt64-n || b.used+n > b.limit {
		return ErrBudgetExceeded
	}
	b.used += n
	return nil
}

func (b *budget) release(n int64) {
	if n <= 0 || n > b.used {
		b.used = 0
		return
	}
	b.used -= n
}

func chargeCount[T any](b *budget, count uint64) error {
	size := uint64(unsafe.Sizeof(*new(T)))
	if count == 0 {
		return nil
	}
	if size == 0 || count > uint64(math.MaxInt64)/size {
		return ErrBudgetExceeded
	}
	return b.charge(int64(count * size))
}

func chargeBytesProduct(b *budget, count, width uint64) error {
	if count == 0 || width == 0 {
		return nil
	}
	if count > uint64(math.MaxInt64)/width {
		return ErrBudgetExceeded
	}
	return b.charge(int64(count * width))
}

func intFromCount(n uint64) (int, error) {
	if n > uint64(math.MaxInt) {
		return 0, ErrBudgetExceeded
	}
	return int(n), nil
}
