package prefixrt

import (
	"net/netip"
	"testing"
)

func buildBenchTable(b *testing.B, n int) *Table {
	b.Helper()
	dir := b.TempDir()
	tbl, err := Open(dir, WithSyncMode(SyncDisabled))
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { tbl.Close() })
	for i := 0; i < n; i++ {
		p, perr := ParsePrefix(u32toCIDR(uint32(i) << 8))
		if perr != nil {
			b.Fatal(perr)
		}
		if err := tbl.Upsert(Route{Prefix: p, NextHop: "nh"}); err != nil {
			b.Fatal(err)
		}
	}
	return tbl
}

func u32toCIDR(v uint32) string {
	return itoaN(int(v>>24&255)) + "." + itoaN(int(v>>16&255)) + "." +
		itoaN(int(v>>8&255)) + ".0/24"
}

func itoaN(n int) string {
	if n == 0 {
		return "0"
	}
	var b [3]byte
	i := len(b)
	for n > 0 {
		i--
		b[i] = byte('0' + n%10)
		n /= 10
	}
	return string(b[i:])
}

// BenchmarkLookupTo measures the allocation-free forwarding hot path.
func BenchmarkLookupTo(b *testing.B) {
	tbl := buildBenchTable(b, 50000)
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("10.0.0.0/8"), NextHop: "x"})
	var dst Route
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		tbl.LookupTo("10.20.30.40", &dst)
	}
}

func BenchmarkLookupAddr(b *testing.B) {
	tbl := buildBenchTable(b, 50000)
	addr := netip.MustParseAddr("10.20.30.40")
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_, _ = tbl.LookupAddr(addr)
	}
}

func BenchmarkUpdate(b *testing.B) {
	tbl := buildBenchTable(b, 10000)
	prefixes := make([]Prefix, 256)
	for i := range prefixes {
		prefixes[i] = MustParsePrefix("192.168." + itoaN(i) + ".0/24")
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_ = tbl.Upsert(Route{Prefix: prefixes[i&255], NextHop: "nh"})
	}
}

func BenchmarkMixedReadWrite(b *testing.B) {
	tbl := buildBenchTable(b, 20000)
	var dst Route
	prefixes := make([]Prefix, 16)
	for i := range prefixes {
		prefixes[i] = MustParsePrefix("172." + itoaN(i) + ".0.0/16")
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if i&7 == 0 {
			_ = tbl.Upsert(Route{Prefix: prefixes[(i>>3)&15], NextHop: "nh"})
		} else {
			tbl.LookupTo("10.20.30.40", &dst)
		}
	}
}
