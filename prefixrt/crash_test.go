package prefixrt

import (
	"math/rand"
	"os"
	"path/filepath"
	"sort"
	"testing"
)

// TestCrashFuzz replays randomized lifetimes. Each "crash" truncates the WAL
// at an arbitrary byte (discarding the never-committed tail) and/or scrambles
// the snapshot index (the backup must rescue it), then reopens. Recovery must
// never surface a corruption error and post-crash answers must match the set
// of mutations that actually survived on disk.
func TestCrashFuzz(t *testing.T) {
	rng := rand.New(rand.NewSource(7))
	dir := t.TempDir()

	prefixes := []string{
		"10.0.0.0/8", "10.2.0.0/16", "10.2.3.0/24", "10.2.3.4/32",
		"172.16.0.0/12", "192.168.0.0/16", "0.0.0.0/0",
		"2001:db8::/32", "2001:db8:1::/48",
	}
	probes := []string{"10.2.3.4", "10.9.9.9", "172.20.0.1", "192.168.5.5", "8.8.8.8", "2001:db8:1::9"}

	tbl, err := Open(dir, WithSyncMode(SyncAlways))
	if err != nil {
		t.Fatal(err)
	}

	// committed is rebuilt from disk after every crash and is the source of
	// truth for what durable state must be.
	rebuildCommitted := func() map[string]string {
		out := map[string]string{}
		snap, serr := readSnapshot(dir)
		if serr != nil {
			t.Fatalf("snapshot read: %v", serr)
		}
		gen := uint64(0)
		if snap != nil {
			gen = snap.generation
			for _, r := range snap.routes {
				out[r.Prefix.String()] = r.NextHop
			}
		}
		entries, _, rerr := readWAL(filepath.Join(dir, walName))
		if rerr != nil {
			t.Fatalf("wal read: %v", rerr)
		}
		for _, e := range entries {
			switch e.recType {
			case recMarker:
				if len(e.payload) >= 8 {
					g := beU64(e.payload)
					if g >= gen {
						out = map[string]string{}
					}
				}
			case recUpsert:
				r, rest, derr := decodeRoute(e.payload)
				if derr != nil || len(rest) != 0 {
					t.Fatalf("bad upsert: %v", derr)
				}
				out[r.Prefix.String()] = r.NextHop
			case recBatch:
				ops, derr := decodeBatch(e.payload)
				if derr != nil {
					t.Fatalf("bad batch: %v", derr)
				}
				for _, op := range ops {
					switch op.Kind {
					case OpUpsert:
						out[op.Route.Prefix.String()] = op.Route.NextHop
					case OpDelete:
						delete(out, op.Route.Prefix.String())
					case OpSwitchHop:
						for k, v := range out {
							if v == op.OldHop {
								out[k] = op.NewHop
							}
						}
					}
				}
			}
		}
		return out
	}

	crashAndReopen := func() {
		if err := tbl.Close(); err != nil {
			t.Fatal(err)
		}
		walPath := filepath.Join(dir, walName)
		if info, err := os.Stat(walPath); err == nil && info.Size() > 0 {
			cut := rng.Int63n(info.Size() + 1)
			if err := os.Truncate(walPath, cut); err != nil {
				t.Fatal(err)
			}
		}
		if rng.Intn(2) == 0 {
			main := filepath.Join(dir, snapName)
			if f, err := os.OpenFile(main, os.O_WRONLY, 0o600); err == nil {
				b := make([]byte, 1+rng.Intn(16))
				rng.Read(b)
				f.WriteAt(b, rng.Int63n(8))
				f.Close()
			}
		}
		re, err := Open(dir, WithSyncMode(SyncAlways))
		if err != nil {
			t.Fatalf("reopen after crash failed: %v", err)
		}
		committed := rebuildCommitted()
		for _, ip := range probes {
			got := ""
			if r, ok := re.Lookup(ip); ok {
				got = r.NextHop
			}
			if want := referenceLPM(committed, ip); got != want {
				t.Fatalf("post-crash LPM mismatch ip=%s got=%q want=%q", ip, got, want)
			}
		}
		tbl = re
	}

	for round := 0; round < 60; round++ {
		pfx := MustParsePrefix(prefixes[rng.Intn(len(prefixes))])
		switch rng.Intn(4) {
		case 0, 1:
			hop := "hop-" + string(rune('A'+rng.Intn(4)))
			if err := tbl.Upsert(Route{Prefix: pfx, NextHop: hop}); err != nil {
				t.Fatal(err)
			}
		case 2:
			if err := tbl.Delete(pfx); err != nil {
				t.Fatal(err)
			}
		case 3:
			oldHop := "hop-" + string(rune('A'+rng.Intn(4)))
			newHop := "hop-" + string(rune('A'+rng.Intn(4)))
			if _, err := tbl.SwitchNextHop(oldHop, newHop); err != nil {
				t.Fatal(err)
			}
		}
		if rng.Intn(5) == 0 {
			if err := tbl.Snapshot(); err != nil {
				t.Fatal(err)
			}
		}
		if rng.Intn(4) == 0 {
			crashAndReopen()
		}
	}
	if err := tbl.Close(); err != nil {
		t.Fatal(err)
	}
}

func referenceLPM(ref map[string]string, ip string) string {
	type cand struct {
		bits int
		hop  string
	}
	var cands []cand
	for pfxText, hop := range ref {
		pfx := MustParsePrefix(pfxText)
		addr, family, valid := parseAddr(ip)
		if !valid || family != pfx.family {
			continue
		}
		if addr.matchPrefix(pfx.addr, pfx.bits) {
			cands = append(cands, cand{pfx.bits, hop})
		}
	}
	if len(cands) == 0 {
		return ""
	}
	sort.Slice(cands, func(i, j int) bool { return cands[i].bits > cands[j].bits })
	return cands[0].hop
}
