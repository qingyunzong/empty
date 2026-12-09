package fdfsproto

import (
	"bytes"
	"testing"
)

// FuzzDecode feeds arbitrary bytes in arbitrary fragments to the decoder.
// Invariants: never panics, and the reassembly buffer never exceeds the
// 16 MiB frame cap.
func FuzzDecode(f *testing.F) {
	f.Add([]byte{0, 0, 0, 0, 0, 0, 0, 0, CmdResp, 0}, 3)
	f.Add([]byte{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 1, 1}, 5)
	f.Add([]byte{0, 0, 0, 0, 0, 0, 0, 5, CmdDownloadFile, 0, 1, 2, 3, 4, 5}, 7)
	f.Fuzz(func(t *testing.T, data []byte, chunk int) {
		if chunk < 1 {
			chunk = 1
		}
		d := NewDecoder(func(Header, []byte) error { return nil })
		for off := 0; off < len(data); {
			n := chunk
			if rem := len(data) - off; n > rem {
				n = rem
			}
			if err := d.Feed(data[off : off+n]); err != nil {
				break // protocol violation: decoder may be reset by caller
			}
			off += n
		}
		if d.Buffered() > HeaderSize+MaxPkgLen {
			t.Fatalf("buffer exceeded cap: %d", d.Buffered())
		}
	})
}

// FuzzParseMetaData checks the round-trip invariant: any stream accepted by
// ParseMetaData re-encodes to exactly itself.
func FuzzParseMetaData(f *testing.F) {
	f.Add([]byte("key\x01value\x02"))
	f.Add([]byte("a\x01\x02b\x01c\x02"))
	f.Add([]byte("junk"))
	f.Fuzz(func(t *testing.T, data []byte) {
		var reenc []byte
		err := ParseMetaData(data, func(key, value []byte) bool {
			reenc = append(reenc, key...)
			reenc = append(reenc, MetaFieldSep)
			reenc = append(reenc, value...)
			reenc = append(reenc, MetaRecordSep)
			return true
		})
		if err != nil {
			return
		}
		if !bytes.Equal(reenc, data) {
			t.Fatalf("accepted stream does not re-encode to itself:\nin:  %q\nout: %q", data, reenc)
		}
	})
}
