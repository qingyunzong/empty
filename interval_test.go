package progress

import (
	"reflect"
	"testing"
)

func TestInsertMergedNormalizesAdjacentAndOverlapping(t *testing.T) {
	tests := []struct {
		name string
		have []Range
		add  Range
		want []Range
	}{
		{
			name: "empty",
			have: nil,
			add:  Range{Start: 2, End: 8},
			want: []Range{{Start: 2, End: 8}},
		},
		{
			name: "adjacent is merged",
			have: []Range{{Start: 0, End: 10}},
			add:  Range{Start: 10, End: 20},
			want: []Range{{Start: 0, End: 20}},
		},
		{
			name: "overlap extends both sides",
			have: []Range{{Start: 10, End: 20}, {Start: 30, End: 40}},
			add:  Range{Start: 15, End: 35},
			want: []Range{{Start: 10, End: 40}},
		},
		{
			name: "duplicate is idempotent",
			have: []Range{{Start: 5, End: 9}},
			add:  Range{Start: 5, End: 9},
			want: []Range{{Start: 5, End: 9}},
		},
		{
			name: "new gap stays separate and ordered",
			have: []Range{{Start: 0, End: 10}, {Start: 30, End: 40}},
			add:  Range{Start: 20, End: 25},
			want: []Range{{Start: 0, End: 10}, {Start: 20, End: 25}, {Start: 30, End: 40}},
		},
		{
			name: "bridges multiple intervals",
			have: []Range{{Start: 0, End: 1}, {Start: 2, End: 3}, {Start: 4, End: 5}},
			add:  Range{Start: 1, End: 4},
			want: []Range{{Start: 0, End: 5}},
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			got := insertMerged(append([]Range(nil), tt.have...), tt.add)
			if !reflect.DeepEqual(got, tt.want) {
				t.Fatalf("insertMerged() = %+v, want %+v", got, tt.want)
			}
		})
	}
}

func TestNormalizeRangesSortsAndDedupes(t *testing.T) {
	input := []Range{
		{Start: 20, End: 30},
		{Start: 0, End: 5},
		{Start: 4, End: 10},
		{Start: 10, End: 12},
		{Start: 100, End: 100},
		{Start: 1, End: 2},
	}
	want := []Range{{Start: 0, End: 12}, {Start: 20, End: 30}}
	if got := NormalizeRanges(input); !reflect.DeepEqual(got, want) {
		t.Fatalf("NormalizeRanges() = %+v, want %+v", got, want)
	}
}

func TestRangeContainsAndLength(t *testing.T) {
	r := Range{Start: 3, End: 7}
	if r.Length() != 4 {
		t.Fatalf("Length() = %d", r.Length())
	}
	for _, key := range []int64{3, 4, 5, 6} {
		if !r.Contains(key) {
			t.Errorf("Contains(%d) = false", key)
		}
	}
	for _, key := range []int64{2, 7, 8} {
		if r.Contains(key) {
			t.Errorf("Contains(%d) = true", key)
		}
	}
}
