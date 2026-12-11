//go:build race

package rdm

import "testing"

// race 检测器约带来 4 倍插桩开销，吞吐数字不代表生产性能，
// 硬性门槛在普通构建（throughput_test.go）中执行。
func TestThroughputSingleCore(t *testing.T) {
	t.Skip("throughput gate skipped under -race; run without -race for the 350k frames/s gate")
}
