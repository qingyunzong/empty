package mvccwatermark

import "math"

// Seq is a monotonic MVCC sequence number. Zero is reserved as invalid.
type Seq uint64

const (
	// InvalidSeq is the zero value and must never be used as a visible sequence.
	InvalidSeq Seq = 0

	// NoWatermark reports that no registered snapshot is active. It is also a
	// conservative upper bound for cleanup thresholds.
	NoWatermark Seq = math.MaxUint64
)

func minSeq(left Seq, right Seq) Seq {
	if left < right {
		return left
	}
	return right
}
