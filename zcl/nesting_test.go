package zcl

import (
	"errors"
	"testing"
)

// TestDeepNestingRejected builds an array-of-array wire frame whose nesting
// exceeds the decoder limit and confirms the guard trips before any panic.
func TestDeepNestingRejected(t *testing.T) {
	// Each array layer: count(2 bytes)=1, element type(1)=Array, then nested.
	depth := maxCompositeDepth + 10
	var buf []byte
	for i := 0; i < depth; i++ {
		buf = append(buf, 0x01, 0x00, uint8(TypeArray))
	}
	// Innermost value: one uint8 member.
	buf = append(buf, 0x01, 0x00, uint8(TypeUint8), 0x2a)

	r := NewReader(buf)
	if _, err := DecodeValue(r, TypeArray); !errors.Is(err, ErrNestedTooDeep) {
		t.Fatalf("deep nesting: want ErrNestedTooDeep, got %v", err)
	}
}

// TestDeepNestingEncodeRejected mirrors the guard on the encode path.
func TestDeepNestingEncodeRejected(t *testing.T) {
	inner := Composite{
		ElementType: TypeUint8,
		Members:     []Element{{Type: TypeUint8, Value: uint64(1)}},
	}
	comp := inner
	for i := 0; i < maxCompositeDepth+5; i++ {
		comp = Composite{
			ElementType: TypeArray,
			Members:     []Element{{Type: TypeArray, Value: comp}},
		}
	}
	w := NewWriter(0)
	if err := EncodeValue(w, TypeArray, comp); !errors.Is(err, ErrNestedTooDeep) {
		t.Fatalf("deep encode: want ErrNestedTooDeep, got %v", err)
	}
}
