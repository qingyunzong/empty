package prefixrt

import (
	"net/netip"
	"testing"
)

func TestParseAddrMatchesNetip(t *testing.T) {
	cases := []string{
		"0.0.0.0", "10.2.3.4", "255.255.255.255", "127.0.0.1",
		"::", "::1", "2001:db8::1", "2001:db8:0:0:1:2:3:4",
		"fe80::1", "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff",
		"2001:db8::192.0.2.1", "::ffff:192.0.2.1",
		"2001:db8:85a3::8a2e:370:7334",
	}
	for _, s := range cases {
		a, f, valid := parseAddr(s)
		if !valid {
			t.Fatalf("parseAddr rejected %q", s)
		}
		want := netip.MustParseAddr(s)
		var wantAddr Addr
		raw := want.As16()
		if want.Is4() {
			copy(wantAddr[:4], raw[12:16])
			if f != V4 {
				t.Fatalf("%s family=%v want V4", s, f)
			}
		} else {
			copy(wantAddr[:], raw[:])
			if f != V6 {
				t.Fatalf("%s family=%v want V6", s, f)
			}
		}
		if a != wantAddr {
			t.Fatalf("parseAddr(%s)=%x want %x", s, a, wantAddr)
		}
	}
}

func TestParseAddrRejectsGarbage(t *testing.T) {
	bad := []string{"", "256.0.0.1", "1.2.3", "1.2.3.4.5", "gggg::1", "2001:::1", "1.2.3.x"}
	for _, s := range bad {
		if _, _, valid := parseAddr(s); valid {
			t.Fatalf("parseAddr unexpectedly accepted %q", s)
		}
	}
}

func TestLookupStringNoAlloc(t *testing.T) {
	dir := t.TempDir()
	tbl, err := Open(dir, WithSyncMode(SyncDisabled))
	if err != nil {
		t.Fatal(err)
	}
	defer tbl.Close()
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("10.0.0.0/8"), NextHop: "x"})
	allocs := testing.AllocsPerRun(100, func() {
		var r Route
		_ = tbl.LookupTo("10.1.2.3", &r)
	})
	if allocs != 0 {
		t.Fatalf("Lookup string allocs=%v want 0", allocs)
	}
}
