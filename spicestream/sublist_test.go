package spicestream_test

import (
	"errors"
	"math"
	"testing"

	"prescreen.local/ps-cc6a3daa3c/spicestream"
)

func TestDecodeValidSubList(t *testing.T) {
	body := validSubListBody()
	list, err := spicestream.DecodeSubList(body, 9)
	if err != nil {
		t.Fatalf("DecodeSubList: %v", err)
	}
	if list.Count != 2 || len(list.Offsets) != 2 {
		t.Fatalf("unexpected list: %+v", list)
	}
	if list.Offsets[0] != 19 || list.Offsets[1] != 28 {
		t.Fatalf("unexpected offsets: %#v", list.Offsets)
	}

	first, err := list.Message(body, 0)
	if err != nil {
		t.Fatal(err)
	}
	if first.Type != spicestream.MessageCommonPing || first.Size != 3 || string(first.Body) != "abc" {
		t.Fatalf("unexpected first message: %+v", first)
	}
	second, err := list.Message(body, 1)
	if err != nil {
		t.Fatal(err)
	}
	if second.Type != 103 || second.Size != 2 || string(second.Body) != "xy" {
		t.Fatalf("unexpected second message: %+v", second)
	}
}

func TestDecodeEmptySubList(t *testing.T) {
	list, err := spicestream.DecodeSubList([]byte{0, 0}, 0)
	if err != nil {
		t.Fatalf("empty list: %v", err)
	}
	if list.Count != 0 || len(list.Offsets) != 0 {
		t.Fatalf("unexpected empty list: %+v", list)
	}
}

func TestMalformedSubListsRejected(t *testing.T) {
	tests := []struct {
		name      string
		offset    uint32
		mutate    func(body []byte)
		wantCycle bool
	}{
		{
			name:   "offset outside body",
			offset: 1000,
		},
		{
			name:   "truncated count",
			offset: 35,
		},
		{
			name:   "count array outside body",
			offset: 9,
			mutate: func(body []byte) {
				putUint16(body, 9, math.MaxUint16)
			},
		},
		{
			name:   "submessage offset outside body",
			offset: 9,
			mutate: func(body []byte) {
				putUint32(body, 11, 1000)
			},
		},
		{
			name:   "submessage size overflow",
			offset: 9,
			mutate: func(body []byte) {
				putUint32(body, 21, math.MaxUint32)
			},
		},
		{
			name:   "offset aliases list",
			offset: 9,
			mutate: func(body []byte) {
				putUint32(body, 11, 9)
			},
			wantCycle: true,
		},
		{
			name:   "duplicate self-referential offset",
			offset: 9,
			mutate: func(body []byte) {
				putUint32(body, 11, 19)
				putUint32(body, 15, 19)
			},
			wantCycle: true,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			body := validSubListBody()
			if tc.mutate != nil {
				tc.mutate(body)
			}
			_, err := spicestream.DecodeSubList(body, tc.offset)
			if err == nil {
				t.Fatal("expected sub-list validation error")
			}
			if tc.wantCycle {
				if !errors.Is(err, spicestream.ErrSubListCycle) {
					t.Fatalf("expected ErrSubListCycle, got %v", err)
				}
			} else if !errors.Is(err, spicestream.ErrSubList) {
				t.Fatalf("expected ErrSubList, got %v", err)
			}
		})
	}
}

func putUint16(body []byte, offset int, value uint16) {
	body[offset] = byte(value)
	body[offset+1] = byte(value >> 8)
}

func putUint32(body []byte, offset int, value uint32) {
	body[offset] = byte(value)
	body[offset+1] = byte(value >> 8)
	body[offset+2] = byte(value >> 16)
	body[offset+3] = byte(value >> 24)
}
