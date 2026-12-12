package banfilter

import (
	"errors"
	"testing"
	"time"
)

func TestCloseIdempotentAndRejectsWrites(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	f, _ := newTestFilter(t, clk)

	if err := f.Ban("k", time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatalf("first close: %v", err)
	}
	if err := f.Close(); err != nil {
		t.Fatalf("second close must be nil, got %v", err)
	}
	if err := f.Ban("k2", time.Hour); !errors.Is(err, ErrClosed) {
		t.Fatalf("Ban after Close: want ErrClosed, got %v", err)
	}
	if err := f.Unban("k"); !errors.Is(err, ErrClosed) {
		t.Fatalf("Unban after Close: want ErrClosed, got %v", err)
	}
}

func TestRejectInvalidKeys(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	f, _ := newTestFilter(t, clk)
	defer f.Close()

	if err := f.Ban("", time.Hour); err == nil {
		t.Fatal("empty key must be rejected")
	}
	huge := make([]byte, maxKeyLen+1)
	if err := f.Ban(string(huge), time.Hour); err == nil {
		t.Fatal("oversized key must be rejected")
	}
}
