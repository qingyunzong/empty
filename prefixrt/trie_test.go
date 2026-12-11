package prefixrt

import (
	"math/rand"
	"testing"
)

func refPrefix(f Family, bits int, a Addr) Prefix {
	p := Prefix{family: f, bits: bits, addr: truncateKey(a, bits)}
	return p
}

// bruteTable is a reference implementation keyed by "bits:addr".
type bruteEntry struct {
	bits int
	key  Addr
	hop  string
}

func bruteLPM(entries []bruteEntry, addr Addr, maxBits int) (string, bool) {
	best := -1
	hop := ""
	for _, e := range entries {
		if addr.matchPrefix(e.key, e.bits) && e.bits > best {
			best = e.bits
			hop = e.hop
		}
	}
	return hop, best >= 0
}

func TestTrieRandomLPM(t *testing.T) {
	rng := rand.New(rand.NewSource(42))
	const maxBits = 32
	var root *node
	var entries []bruteEntry
	seen := map[[17]byte]bool{}

	for iter := 0; iter < 4000; iter++ {
		bits := rng.Intn(maxBits + 1)
		var a Addr
		rng.Read(a[:])
		key := truncateKey(a, bits)
		mapKey := [17]byte{byte(bits)}
		copy(mapKey[1:], key[:])
		hop := label(bits, key)

		if rng.Intn(3) == 0 && seen[mapKey] {
			root = remove(root, key, bits, 0)
			delete(seen, mapKey)
			var kept []bruteEntry
			for _, e := range entries {
				k := [17]byte{byte(e.bits)}
				copy(k[1:], e.key[:])
				if k != mapKey {
					kept = append(kept, e)
				}
			}
			entries = kept
		} else {
			p := refPrefix(V4, bits, key)
			r := &Route{Prefix: p, NextHop: hop}
			root = insert(root, key, bits, r, 0)
			if !seen[mapKey] {
				seen[mapKey] = true
				entries = append(entries, bruteEntry{bits: bits, key: key, hop: hop})
			} else {
				for i := range entries {
					if entries[i].bits == bits && entries[i].key == key {
						entries[i].hop = hop
					}
				}
			}
		}

		for probe := 0; probe < 8; probe++ {
			var q Addr
			rng.Read(q[:])
			got, gotOK := longestPrefix(root, q, 0), false
			gotHop := ""
			if got != nil {
				gotOK = true
				gotHop = got.NextHop
			}
			wantHop, wantOK := bruteLPM(entries, q, maxBits)
			if gotOK != wantOK || (gotOK && gotHop != wantHop) {
				t.Fatalf("LPM mismatch iter=%d q=%x got=%v want=%v", iter, q, gotHop, wantHop)
			}
		}
	}
}

func label(bits int, key Addr) string {
	return string(append([]byte{byte(bits)}, key[:]...))
}

func TestTrieExactGetAndDefault(t *testing.T) {
	var root *node
	p0 := MustParsePrefix("0.0.0.0/0")
	root = insert(root, p0.addr, p0.bits, &Route{Prefix: p0, NextHop: "default"}, 0)

	p8 := MustParsePrefix("10.0.0.0/8")
	root = insert(root, p8.addr, p8.bits, &Route{Prefix: p8, NextHop: "ten"}, 0)

	if r := longestPrefix(root, MustParsePrefix("8.8.8.8/32").addr, 0); r == nil || r.NextHop != "default" {
		t.Fatalf("expected default route, got %v", r)
	}
	if r := longestPrefix(root, MustParsePrefix("10.2.3.4/32").addr, 0); r == nil || r.NextHop != "ten" {
		t.Fatalf("expected ten, got %v", r)
	}
	if exactGet(root, p8.addr, p8.bits, 0) == nil {
		t.Fatal("exact get failed for /8")
	}
	if exactGet(root, MustParsePrefix("10.0.0.0/12").addr, 12, 0) != nil {
		t.Fatal("unexpected exact match")
	}

	root = remove(root, p8.addr, p8.bits, 0)
	if exactGet(root, p8.addr, p8.bits, 0) != nil {
		t.Fatal("delete failed")
	}
	if r := longestPrefix(root, MustParsePrefix("10.2.3.4/32").addr, 0); r == nil || r.NextHop != "default" {
		t.Fatal("fallback to default failed after delete")
	}
}

func TestTrieV6(t *testing.T) {
	var root *node
	p := MustParsePrefix("2001:db8::/32")
	root = insert(root, p.addr, p.bits, &Route{Prefix: p, NextHop: "v6hop"}, 0)
	q := MustParsePrefix("2001:db8:1::1/128")
	if r := longestPrefix(root, q.addr, 0); r == nil || r.NextHop != "v6hop" {
		t.Fatalf("v6 LPM failed: %v", r)
	}
	other := MustParsePrefix("2001:db9::/32")
	if longestPrefix(root, other.addr, 0) != nil {
		t.Fatal("unexpected v6 match")
	}
}

func TestBitsCommonPrefix(t *testing.T) {
	a := Addr{0xFF, 0x0F}
	b := Addr{0xFF, 0x07}
	if got := commonPrefixLen(a, b, 16); got != 12 {
		t.Fatalf("commonPrefixLen=%d want 12", got)
	}
	c := Addr{0x80}
	d := Addr{0x00}
	if got := commonPrefixLen(c, d, 8); got != 0 {
		t.Fatalf("commonPrefixLen=%d want 0", got)
	}
}
