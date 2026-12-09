package intervallock_test

import (
	"testing"

	"prescreen.local/ps-bd3f929951/intervallock"
)

func TestRangePrefixBoundaries(t *testing.T) {
	prefixK := intervallock.PrefixRange("k-")
	if !prefixK.ContainsKey("k-001") || !prefixK.ContainsKey("k-zzz") {
		t.Fatal("prefix k- should contain ordinary keys")
	}
	if prefixK.ContainsKey("k.") || prefixK.ContainsKey("a") {
		t.Fatal("prefix k- boundary is wrong")
	}

	carry := intervallock.PrefixRange("a\xff")
	if !carry.ContainsKey("a\xff\x00") || !carry.ContainsKey("a\xff\xff") {
		t.Fatal("carry prefix should contain extended 0xff keys")
	}
	if carry.ContainsKey("b") || carry.ContainsKey("b\x00") {
		t.Fatal("carry prefix upper bound should truncate carried bytes")
	}

	allFF := intervallock.PrefixRange("\xff\xff")
	if !allFF.High.Unbounded || !allFF.ContainsKey("\xff\xff\x00") {
		t.Fatal("all-0xff prefix should be unbounded")
	}

	full := intervallock.FullRange()
	if !full.ContainsKey("") || !full.ContainsKey("any-key") {
		t.Fatal("full range should contain every key")
	}
}

func TestRangeOverlapAndAdjacency(t *testing.T) {
	tests := []struct {
		name string
		a, b intervallock.Range
		want bool
	}{
		{"same point", intervallock.PointRange("k"), intervallock.PointRange("k"), true},
		{"half open adjacent", intervallock.HalfOpenRange("a", "b"), intervallock.HalfOpenRange("b", "c"), false},
		{"closed adjacent share endpoint", intervallock.ClosedRange("a", "b"), intervallock.ClosedRange("b", "c"), true},
		{"overlapping prefix", intervallock.PrefixRange("k-0"), intervallock.PointRange("k-042"), true},
		{"disjoint prefixes", intervallock.PrefixRange("a"), intervallock.PrefixRange("b"), false},
		{"point inside half open", intervallock.HalfOpenRange("a", "c"), intervallock.PointRange("b"), true},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			if got := tc.a.Overlaps(tc.b); got != tc.want {
				t.Fatalf("Overlaps() = %v, want %v", got, tc.want)
			}
			if got := tc.b.Overlaps(tc.a); got != tc.want {
				t.Fatalf("reversed Overlaps() = %v, want %v", got, tc.want)
			}
		})
	}
}

func TestRangeValidation(t *testing.T) {
	if !intervallock.HalfOpenRange("a", "b").Valid() {
		t.Fatal("ordered half-open range should be valid")
	}
	if intervallock.HalfOpenRange("b", "a").Valid() {
		t.Fatal("reversed range should be invalid")
	}
	if intervallock.HalfOpenRange("k", "k").Valid() {
		t.Fatal("empty half-open range should be invalid")
	}
	if !intervallock.PointRange("k").Valid() {
		t.Fatal("point range should be valid")
	}
}
