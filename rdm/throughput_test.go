//go:build !race

package rdm

import (
	"math/rand"
	"testing"
	"time"
)

// TestThroughputSingleCore 仅在无 race 插桩的普通构建中执行硬性吞吐门槛。
// race 构建的等价跳过版本见 throughput_race_test.go。
func TestThroughputSingleCore(t *testing.T) {
	const targetFPS = 350_000
	rng := rand.New(rand.NewSource(11))
	block, frames := buildStream(t, 4096, rng)

	dec := NewDecoder(func(Frame) {})

	// 预热，让常规优化路径稳定。
	for i := 0; i < 8; i++ {
		if _, err := dec.Write(block); err != nil {
			t.Fatal(err)
		}
	}

	start := time.Now()
	const rounds = 100
	for i := 0; i < rounds; i++ {
		if _, err := dec.Write(block); err != nil {
			t.Fatal(err)
		}
	}
	elapsed := time.Since(start)

	fps := float64(uint64(rounds*len(frames))) / elapsed.Seconds()
	t.Logf("block throughput: %.0f frames/s over %s (target %d)", fps, elapsed, targetFPS)
	if fps < targetFPS {
		t.Fatalf("block throughput %.0f frames/s below target %d", fps, targetFPS)
	}

	// 逐字节热路径（最保守喂法）同样需要达标，锁与状态机本身不能成为瓶颈。
	count := uint64(0)
	decByte := NewDecoder(func(Frame) { count++ })
	start = time.Now()
	for _, b := range block {
		if _, err := decByte.Write([]byte{b}); err != nil {
			t.Fatal(err)
		}
	}
	elapsed = time.Since(start)
	fpsByte := float64(count) / elapsed.Seconds()
	t.Logf("byte-at-a-time throughput: %.0f frames/s", fpsByte)
	if fpsByte < targetFPS {
		t.Fatalf("byte feed throughput %.0f frames/s below target %d", fpsByte, targetFPS)
	}
}
