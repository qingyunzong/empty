package fdfsproto

import (
	"errors"
	"reflect"
	"testing"
)

type kv struct{ k, v string }

func collectMeta(t *testing.T, data []byte) []kv {
	t.Helper()
	var out []kv
	err := ParseMetaData(data, func(key, value []byte) bool {
		out = append(out, kv{string(key), string(value)})
		return true
	})
	if err != nil {
		t.Fatalf("ParseMetaData: %v", err)
	}
	return out
}

func TestMetaDataRoundTrip(t *testing.T) {
	want := []kv{
		{"filename", "wKgBaF.jpg"},
		{"ext_name", "jpg"},
		{"file_size", "12345"},
		{"empty", ""},
	}
	var b MetaDataBuilder
	for _, p := range want {
		if err := b.Add(p.k, p.v); err != nil {
			t.Fatal(err)
		}
	}
	got := collectMeta(t, b.Bytes())
	if !reflect.DeepEqual(want, got) {
		t.Fatalf("round trip: want %+v, got %+v", want, got)
	}
	b.Reset()
	if b.Len() != 0 {
		t.Fatalf("Len after Reset = %d", b.Len())
	}
	if err := b.Add("k", "v"); err != nil {
		t.Fatal(err)
	}
	if got := collectMeta(t, b.Bytes()); !reflect.DeepEqual(got, []kv{{"k", "v"}}) {
		t.Fatalf("after Reset: %+v", got)
	}
}

func TestMetaDataBuilderRejectsInjection(t *testing.T) {
	var b MetaDataBuilder
	for _, tc := range []struct {
		k, v string
		want error
	}{
		{"", "v", ErrMetaEmptyKey},
		{"a\x01b", "v", ErrMetaDelimiter},
		{"a\x02b", "v", ErrMetaDelimiter},
		{"k", "v\x01w", ErrMetaDelimiter},
		{"k", "v\x02w", ErrMetaDelimiter},
	} {
		if err := b.Add(tc.k, tc.v); !errors.Is(err, tc.want) {
			t.Errorf("Add(%q,%q): want %v, got %v", tc.k, tc.v, tc.want, err)
		}
	}
	if b.Len() != 0 {
		t.Fatalf("rejected records leaked into buffer: %q", b.Bytes())
	}
}

func TestMetaDataParseRejectsTampering(t *testing.T) {
	for _, tc := range []struct {
		name string
		data string
		want error
	}{
		{"truncated after key", "key\x01value", ErrMetaTruncated},
		{"truncated mid key", "key", ErrMetaTruncated},
		{"dangling record sep", "key\x01value\x02junk", ErrMetaTruncated},
		{"empty key", "\x01value\x02", ErrMetaEmptyKey},
		{"record sep inside key", "ke\x02y\x01v\x02", ErrMetaDelimiter},
		{"field sep inside value", "k\x01va\x01l\x02", ErrMetaDelimiter},
		{"swapped separators", "key\x02value\x01", ErrMetaDelimiter},
	} {
		err := ParseMetaData([]byte(tc.data), func(_, _ []byte) bool { return true })
		if !errors.Is(err, tc.want) {
			t.Errorf("%s: want %v, got %v", tc.name, tc.want, err)
		}
	}
}

func TestMetaDataEarlyStop(t *testing.T) {
	var b MetaDataBuilder
	_ = b.Add("a", "1")
	_ = b.Add("b", "2")
	_ = b.Add("c", "3")
	n := 0
	err := ParseMetaData(b.Bytes(), func(_, _ []byte) bool {
		n++
		return false
	})
	if err != nil {
		t.Fatal(err)
	}
	if n != 1 {
		t.Fatalf("yield called %d times after false, want 1", n)
	}
}
