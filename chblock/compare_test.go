package chblock_test

import (
	"fmt"
	"reflect"

	ch "prescreen.local/ps-ae45395211/chblock"
)

func diffBlocks(a, b *ch.Block) string {
	return fmt.Sprintf("got columns=%d rows=%d; want columns=%d rows=%d", len(a.Columns), a.Rows, len(b.Columns), b.Rows)
}

func valuesEqual(got, want []ch.Value) bool {
	if len(got) != len(want) {
		return false
	}
	for i := range got {
		if !valueEqual(got[i], want[i]) {
			return false
		}
	}
	return true
}

func valueEqual(got, want ch.Value) bool {
	if got.Kind != want.Kind || got.Null != want.Null || got.U != want.U || got.I != want.I || got.F != want.F || got.Text != want.Text {
		return false
	}
	if !reflect.DeepEqual(got.Raw, want.Raw) || !reflect.DeepEqual(got.Map, want.Map) {
		return false
	}
	if len(got.Array) != len(want.Array) || len(got.Tuple) != len(want.Tuple) {
		return false
	}
	for i := range got.Array {
		if !valueEqual(got.Array[i], want.Array[i]) {
			return false
		}
	}
	for i := range got.Tuple {
		if !valueEqual(got.Tuple[i], want.Tuple[i]) {
			return false
		}
	}
	for i := range got.Map {
		if !valueEqual(got.Map[i].Key, want.Map[i].Key) || !valueEqual(got.Map[i].Value, want.Map[i].Value) {
			return false
		}
	}
	return true
}
