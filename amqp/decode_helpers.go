package amqp

import (
	"math"
	"time"
)

func float32fromBits(u uint32) float32 { return math.Float32frombits(u) }
func float64fromBits(u uint64) float64 { return math.Float64frombits(u) }

func timestampMilli(u uint64) time.Time {
	return time.UnixMilli(int64(u)).UTC()
}
