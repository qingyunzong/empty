package fdfsproto

import (
	"errors"
	"strings"
	"testing"
)

func TestGroupNameRoundTrip(t *testing.T) {
	for _, name := range []string{"g", "group1", "GROUP-2_0.x", strings.Repeat("a", 16)} {
		field, err := AppendGroupName(nil, name)
		if err != nil {
			t.Fatalf("%q: %v", name, err)
		}
		if len(field) != GroupNameLen {
			t.Fatalf("%q: field is %d bytes, want %d", name, len(field), GroupNameLen)
		}
		got, err := ParseGroupName(field)
		if err != nil {
			t.Fatalf("%q: parse: %v", name, err)
		}
		if got != name {
			t.Fatalf("%q: round trip gave %q", name, got)
		}
	}
}

func TestGroupNameEncodeRejects(t *testing.T) {
	for _, tc := range []struct {
		name string
		want error
	}{
		{"", ErrGroupNameEmpty},
		{strings.Repeat("a", 17), ErrGroupNameTooLong},
		{"bad/name", ErrGroupNameChar},
		{"bad name", ErrGroupNameChar},
		{"bad\x01name", ErrGroupNameChar},
		{"bad\x02name", ErrGroupNameChar},
		{"bad\x00name", ErrGroupNameChar},
		{"中文组", ErrGroupNameChar},
	} {
		if _, err := AppendGroupName(nil, tc.name); !errors.Is(err, tc.want) {
			t.Errorf("%q: want %v, got %v", tc.name, tc.want, err)
		}
	}
}

func TestGroupNameParseRejects(t *testing.T) {
	mk := func(fill func(f []byte)) []byte {
		f := make([]byte, GroupNameLen)
		copy(f, "group1")
		fill(f)
		return f
	}

	// Garbage after the NUL terminator: missing zero-padding alignment.
	dirty := mk(func(f []byte) { f[10] = 'X' })
	if _, err := ParseGroupName(dirty); !errors.Is(err, ErrGroupNamePadding) {
		t.Fatalf("dirty padding: want ErrGroupNamePadding, got %v", err)
	}

	// All 16 bytes non-zero with an illegal character inside.
	full := mk(func(f []byte) {
		for i := range f {
			f[i] = 'a'
		}
		f[3] = '/'
	})
	if _, err := ParseGroupName(full); !errors.Is(err, ErrGroupNameChar) {
		t.Fatalf("illegal char: want ErrGroupNameChar, got %v", err)
	}

	// Leading NUL = empty name.
	empty := make([]byte, GroupNameLen)
	if _, err := ParseGroupName(empty); !errors.Is(err, ErrGroupNameEmpty) {
		t.Fatalf("empty: want ErrGroupNameEmpty, got %v", err)
	}

	// Wrong field width.
	if _, err := ParseGroupName(make([]byte, 15)); !errors.Is(err, ErrGroupFieldSize) {
		t.Fatalf("short field: want ErrGroupFieldSize, got %v", err)
	}
	if _, err := ParseGroupName(make([]byte, 17)); !errors.Is(err, ErrGroupFieldSize) {
		t.Fatalf("long field: want ErrGroupFieldSize, got %v", err)
	}
}
