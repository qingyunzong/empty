package blocksync

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"io"
	"math/rand"
	"os"
	"path/filepath"
	"testing"
)

// ---- weak checksum ---------------------------------------------------------

func TestWeakSumAndRoller(t *testing.T) {
	rng := rand.New(rand.NewSource(1))
	for iter := 0; iter < 200; iter++ {
		size := 1 + rng.Intn(128)
		// One contiguous sequence: the first size bytes form the initial
		// window; later bytes slide in one position at a time.
		seq := make([]byte, size+400)
		rng.Read(seq)
		window := append([]byte(nil), seq[:size]...)
		roller := NewRoller(window, size)
		if got, want := roller.Value(), WeakSum(window); got != want {
			t.Fatalf("initial roller value %08x != WeakSum %08x", got, want)
		}

		// Slide the window over the sequence tail and verify every O(1) roll
		// against an independent full recomputation of the new window.
		for i := 0; i < 400; i++ {
			roller.Advance(window[0], seq[size+i])
			next := make([]byte, size)
			copy(next, window[1:])
			next[size-1] = seq[size+i]
			window = next
			if got, want := roller.Value(), WeakSum(window); got != want {
				t.Fatalf("rolled value %08x != recomputed %08x at offset %d", got, want, i)
			}
		}
	}
}

func TestWeakSumFormula(t *testing.T) {
	block := []byte{1, 3, 5}
	// a = 1+3+5 = 9; b = 3*1 + 2*3 + 1*5 = 14.
	want := uint32(14)<<16 | uint32(9)
	if got := WeakSum(block); got != want {
		t.Fatalf("WeakSum = %08x, want %08x", got, want)
	}
}

// ---- block size selection --------------------------------------------------

func TestChooseBlockSize(t *testing.T) {
	cases := []struct {
		size int64
		want int
	}{
		{-1, 512},
		{0, 512},
		{100, 512},
		{1 << 10, 512},
		{1 << 20, 1024},  // sqrt(1MiB) = 1KiB
		{1 << 30, 32768}, // sqrt(1GiB) = 32KiB
		{1 << 40, 1 << 20},
	}
	for _, c := range cases {
		if got := ChooseBlockSize(c.size); got != c.want {
			t.Errorf("ChooseBlockSize(%d) = %d, want %d", c.size, got, c.want)
		}
	}
}

// ---- signature serialization -----------------------------------------------

func TestSignatureRoundTrip(t *testing.T) {
	base := make([]byte, 4096+7)
	rand.New(rand.NewSource(2)).Read(base)
	sig, err := BuildSignature(bytes.NewReader(base), int64(len(base)), Options{BlockSize: 64})
	if err != nil {
		t.Fatal(err)
	}
	var buf bytes.Buffer
	if _, err := sig.WriteTo(&buf); err != nil {
		t.Fatal(err)
	}
	got, err := ReadSignature(&buf)
	if err != nil {
		t.Fatal(err)
	}
	if got.BlockSize != sig.BlockSize || got.StrongHashLen != sig.StrongHashLen ||
		got.BaseSize != sig.BaseSize || len(got.Blocks) != len(sig.Blocks) ||
		!bytes.Equal(got.Salt, sig.Salt) || !bytes.Equal(got.BaseHash, sig.BaseHash) {
		t.Fatal("serialized signature fields mismatch")
	}
	for i := range sig.Blocks {
		if got.Blocks[i].Index != sig.Blocks[i].Index ||
			got.Blocks[i].Weak != sig.Blocks[i].Weak ||
			!bytes.Equal(got.Blocks[i].Strong, sig.Blocks[i].Strong) {
			t.Fatalf("block %d mismatch: %+v vs %+v", i, got.Blocks[i], sig.Blocks[i])
		}
	}
}

func TestSaltOptions(t *testing.T) {
	base := []byte("hello blocksync world")
	s1, err := BuildSignature(bytes.NewReader(base), int64(len(base)), Options{BlockSize: 4})
	if err != nil {
		t.Fatal(err)
	}
	s2, err := BuildSignature(bytes.NewReader(base), int64(len(base)), Options{BlockSize: 4})
	if err != nil {
		t.Fatal(err)
	}
	if len(s1.Salt) != DefaultSaltLen || bytes.Equal(s1.Salt, s2.Salt) {
		t.Fatalf("expected distinct random salts, got %x and %x", s1.Salt, s2.Salt)
	}
	if !bytes.Equal(s1.Blocks[0].Strong, StrongHash(s1.Salt, base[:4], s1.StrongHashLen)) {
		t.Fatal("strong hash does not match salted SHA-256 truncation")
	}

	noSalt, err := BuildSignature(bytes.NewReader(base), int64(len(base)),
		Options{BlockSize: 4, Salt: []byte{}})
	if err != nil {
		t.Fatal(err)
	}
	if len(noSalt.Salt) != 0 {
		t.Fatalf("expected disabled salt, got %x", noSalt.Salt)
	}

	if _, err := BuildSignature(bytes.NewReader(base), int64(len(base)),
		Options{BlockSize: 4, StrongHashLen: 33}); err == nil {
		t.Fatal("expected error for strong hash length > 32")
	}
}

// ---- delta instruction parsing helper --------------------------------------

type deltaOp struct {
	op         byte
	idx, count uint64
	litLen     uint64
}

func parseDelta(t *testing.T, data []byte) (blockSize, blockCount int, ops []deltaOp, targetHash []byte) {
	t.Helper()
	r := bytes.NewReader(data)
	bs, bc, baseHash, err := readDeltaHeader(r)
	if err != nil {
		t.Fatal(err)
	}
	if len(baseHash) != sha256.Size {
		t.Fatal("bad base hash length")
	}
	br := byteReaderAt{r: r}
	for {
		op, err := br.ReadByte()
		if err != nil {
			t.Fatalf("missing op/end: %v", err)
		}
		switch op {
		case OpLiteral:
			n, err := binary.ReadUvarint(br)
			if err != nil {
				t.Fatal(err)
			}
			if _, err := r.Seek(int64(n), io.SeekCurrent); err != nil {
				t.Fatal(err)
			}
			ops = append(ops, deltaOp{op: op, litLen: n})
		case OpCopy:
			idx, err := binary.ReadUvarint(br)
			if err != nil {
				t.Fatal(err)
			}
			count, err := binary.ReadUvarint(br)
			if err != nil {
				t.Fatal(err)
			}
			ops = append(ops, deltaOp{op: op, idx: idx, count: count})
		case OpEnd:
			targetHash = make([]byte, sha256.Size)
			if _, err := io.ReadFull(r, targetHash); err != nil {
				t.Fatal(err)
			}
			return bs, bc, ops, targetHash
		default:
			t.Fatalf("unknown opcode %d", op)
		}
	}
}

func roundTrip(t *testing.T, base, target []byte, opts Options) []byte {
	t.Helper()
	sig, err := BuildSignature(bytes.NewReader(base), int64(len(base)), opts)
	if err != nil {
		t.Fatal(err)
	}
	var delta bytes.Buffer
	if _, err := GenerateDelta(bytes.NewReader(target), sig, &delta); err != nil {
		t.Fatal(err)
	}
	var out bytes.Buffer
	if err := Patch(bytes.NewReader(delta.Bytes()), bytes.NewReader(base), int64(len(base)), &out); err != nil {
		t.Fatalf("patch failed: %v", err)
	}
	if !bytes.Equal(out.Bytes(), target) {
		t.Fatalf("reconstruction mismatch: got %d bytes, want %d", out.Len(), len(target))
	}
	wantHash := sha256.Sum256(target)
	if _, _, _, targetHash := parseDelta(t, delta.Bytes()); !bytes.Equal(targetHash, wantHash[:]) {
		t.Fatal("delta trailer does not match target SHA-256")
	}
	return delta.Bytes()
}

// ---- head insertion: near-total block reuse --------------------------------

func TestHeadInsertOneByte(t *testing.T) {
	const blockSize = 16
	const numBlocks = 40
	base := make([]byte, blockSize*numBlocks)
	rng := rand.New(rand.NewSource(3))
	rng.Read(base)

	target := append([]byte{0xA5}, base...)
	delta := roundTrip(t, base, target, Options{BlockSize: blockSize})

	bs, bc, ops, _ := parseDelta(t, delta)
	if bs != blockSize || bc != numBlocks {
		t.Fatalf("header mismatch: blockSize=%d blockCount=%d", bs, bc)
	}

	var literalBytes, copyBlocks, literalOps, copyOps int
	for _, op := range ops {
		switch op.op {
		case OpLiteral:
			literalOps++
			literalBytes += int(op.litLen)
		case OpCopy:
			copyOps++
			copyBlocks += int(op.count)
		}
	}
	if literalBytes != 1 {
		t.Fatalf("expected exactly 1 literal byte, got %d", literalBytes)
	}
	if literalOps != 1 {
		t.Fatalf("expected a single merged LITERAL op, got %d", literalOps)
	}
	if copyOps != 1 || copyBlocks != numBlocks {
		t.Fatalf("expected one merged COPY covering all %d blocks, got ops=%d blocks=%d",
			numBlocks, copyOps, copyBlocks)
	}
	reuse := float64(copyBlocks*blockSize) / float64(len(target))
	if reuse < 0.99 {
		t.Fatalf("block reuse %.4f below 99%%", reuse)
	}
}

// ---- random multi-point inserts/deletes/shifts -----------------------------

func TestRandomMutations(t *testing.T) {
	rng := rand.New(rand.NewSource(42))
	for iter := 0; iter < 60; iter++ {
		size := rng.Intn(5000)
		base := make([]byte, size)
		rng.Read(base)
		target := mutate(rng, append([]byte(nil), base...))

		opts := Options{BlockSize: 1 + rng.Intn(31)}
		roundTrip(t, base, target, opts)
	}
}

func mutate(rng *rand.Rand, b []byte) []byte {
	for step := 0; step < 8; step++ {
		if len(b) == 0 {
			b = append(b, byte(rng.Intn(256)))
			continue
		}
		pos := rng.Intn(len(b) + 1)
		switch rng.Intn(4) {
		case 0: // insert
			ins := make([]byte, 1+rng.Intn(20))
			rng.Read(ins)
			b = append(b[:pos], append(ins, b[pos:]...)...)
		case 1: // delete
			end := pos + 1 + rng.Intn(20)
			if end > len(b) {
				end = len(b)
			}
			b = append(b[:pos], b[end:]...)
		case 2: // overwrite
			end := pos + 1 + rng.Intn(16)
			if end > len(b) {
				end = len(b)
			}
			for i := pos; i < end; i++ {
				b[i] = byte(rng.Intn(256))
			}
		case 3: // move a chunk to another offset
			if len(b) < 4 {
				continue
			}
			lo := rng.Intn(len(b) - 1)
			hi := lo + 1 + rng.Intn(len(b)-lo)
			chunk := append([]byte(nil), b[lo:hi]...)
			rest := append(b[:lo], b[hi:]...)
			dest := rng.Intn(len(rest) + 1)
			b = append(rest[:dest], append(chunk, rest[dest:]...)...)
		}
	}
	return b
}

func TestBlockSwapAndTail(t *testing.T) {
	const blockSize = 5
	base := []byte("0000011111222223333344") // 4 full blocks + 2-byte tail
	// Swap the first and third full blocks.
	target := append([]byte(nil), base...)
	copy(target[0:5], base[10:15])
	copy(target[10:15], base[0:5])
	roundTrip(t, base, target, Options{BlockSize: blockSize})

	// Edits straddling every block boundary and the short tail block.
	rng := rand.New(rand.NewSource(7))
	for i := 0; i < 30; i++ {
		t2 := append([]byte(nil), base...)
		pos := rng.Intn(len(t2) + 1)
		t2 = append(t2[:pos], append([]byte{0xFF, 0xEE}, t2[pos:]...)...)
		roundTrip(t, base, t2, Options{BlockSize: blockSize})
	}
}

// ---- deliberately constructed weak-checksum collision ----------------------

func TestWeakCollisionRejectedByStrongHash(t *testing.T) {
	// (1,3,5) and (2,1,6) share both weak sums:
	// a = 9 for both; b = 14 for both. Their strong hashes must differ.
	blockA := []byte{1, 3, 5}
	blockB := []byte{2, 1, 6}
	if WeakSum(blockA) != WeakSum(blockB) {
		t.Fatal("test fixture is not a weak-checksum collision")
	}
	salt := []byte("fixed-salt")
	if bytes.Equal(StrongHash(salt, blockA, 16), StrongHash(salt, blockB, 16)) {
		t.Fatal("strong hashes unexpectedly equal for distinct blocks")
	}

	base := append(append([]byte(nil), blockA...), blockA...)
	target := append(append([]byte(nil), blockB...), blockB...)

	sig, err := BuildSignature(bytes.NewReader(base), int64(len(base)),
		Options{BlockSize: 3, Salt: salt})
	if err != nil {
		t.Fatal(err)
	}

	// The internal two-level lookup must refuse the colliding window.
	enc := &deltaEncoder{sig: sig, table: map[uint32][]int{}}
	for i, blk := range sig.Blocks {
		enc.table[blk.Weak] = append(enc.table[blk.Weak], i)
	}
	if _, ok := enc.find(blockB, WeakSum(blockB)); ok {
		t.Fatal("weak collision produced a false block match")
	}

	// The full pipeline still reconstructs the target exactly, using literals.
	var delta bytes.Buffer
	if _, err := GenerateDelta(bytes.NewReader(target), sig, &delta); err != nil {
		t.Fatal(err)
	}
	_, _, ops, _ := parseDelta(t, delta.Bytes())
	for _, op := range ops {
		if op.op == OpCopy {
			t.Fatal("no COPY instruction may be emitted for a weak-only collision")
		}
	}
	var out bytes.Buffer
	if err := Patch(bytes.NewReader(delta.Bytes()), bytes.NewReader(base), int64(len(base)), &out); err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(out.Bytes(), target) {
		t.Fatal("target reconstructed incorrectly despite collision")
	}
}

// ---- integrity guards ------------------------------------------------------

func TestBaselineMismatchRejected(t *testing.T) {
	base := []byte("the quick brown fox jumps over the lazy dog")
	target := []byte("the quick red fox jumps over the lazy dog!!")
	sig, err := BuildSignature(bytes.NewReader(base), int64(len(base)), Options{BlockSize: 7})
	if err != nil {
		t.Fatal(err)
	}
	var delta bytes.Buffer
	if _, err := GenerateDelta(bytes.NewReader(target), sig, &delta); err != nil {
		t.Fatal(err)
	}

	wrong := append([]byte(nil), base...)
	wrong[0] ^= 0xFF
	var out bytes.Buffer
	err = Patch(bytes.NewReader(delta.Bytes()), bytes.NewReader(wrong), int64(len(wrong)), &out)
	if !errors.Is(err, ErrBaselineMismatch) {
		t.Fatalf("expected ErrBaselineMismatch, got %v", err)
	}
	if out.Len() != 0 {
		t.Fatal("output must stay empty when the baseline guard rejects the patch")
	}
}

func TestTamperedDeltaRejected(t *testing.T) {
	base := make([]byte, 500)
	rand.New(rand.NewSource(11)).Read(base)
	target := append([]byte(nil), base...)
	target[123] ^= 0x0F
	sig, err := BuildSignature(bytes.NewReader(base), int64(len(base)), Options{BlockSize: 13})
	if err != nil {
		t.Fatal(err)
	}

	build := func() []byte {
		var d bytes.Buffer
		if _, err := GenerateDelta(bytes.NewReader(target), sig, &d); err != nil {
			t.Fatal(err)
		}
		return d.Bytes()
	}

	// Flip a byte inside a literal payload: target hash must fail.
	tampered := append([]byte(nil), build()...)
	for i := len(tampered) - sha256.Size - 1; i >= 0; i-- {
		if tampered[i] == OpLiteral {
			// Flip the first payload byte after opcode + uvarint length.
			j := i + 1
			for tampered[j]&0x80 != 0 {
				j++
			}
			tampered[j+1] ^= 0xAA
			break
		}
	}
	var out bytes.Buffer
	if err := Patch(bytes.NewReader(tampered), bytes.NewReader(base), int64(len(base)), &out); err == nil {
		t.Fatal("expected target integrity failure for tampered literal")
	} else if !errors.Is(err, ErrTargetMismatch) && !errors.Is(err, ErrCorruptDelta) {
		t.Fatalf("unexpected error %v", err)
	}

	// Corrupt the trailer target hash directly.
	badTrailer := append([]byte(nil), build()...)
	badTrailer[len(badTrailer)-1] ^= 0x01
	out.Reset()
	if err := Patch(bytes.NewReader(badTrailer), bytes.NewReader(base), int64(len(base)), &out); !errors.Is(err, ErrTargetMismatch) {
		t.Fatalf("expected ErrTargetMismatch, got %v", err)
	}

	// Truncated streams must be reported as corrupt, never panic.
	full := build()
	for _, cut := range []int{1, 10, len(full) / 2, len(full) - 1} {
		out.Reset()
		if err := Patch(bytes.NewReader(full[:cut]), bytes.NewReader(base), int64(len(base)), &out); !errors.Is(err, ErrCorruptDelta) {
			t.Fatalf("truncation at %d: expected ErrCorruptDelta, got %v", cut, err)
		}
	}

	// Trailing garbage after the trailer is corrupt too.
	garbage := append(append([]byte(nil), build()...), 0x00)
	out.Reset()
	if err := Patch(bytes.NewReader(garbage), bytes.NewReader(base), int64(len(base)), &out); !errors.Is(err, ErrCorruptDelta) {
		t.Fatalf("expected ErrCorruptDelta for trailing bytes, got %v", err)
	}
}

// ---- empty files, tiny files, tail blocks ----------------------------------

func TestEmptyAndSmallFiles(t *testing.T) {
	payloads := [][]byte{
		nil,
		{},
		{'x'},
		[]byte("tiny"),
		make([]byte, 1),
		make([]byte, 511),
	}
	rng := rand.New(rand.NewSource(5))
	for _, p := range payloads {
		rng.Read(p)
	}
	for _, base := range payloads {
		for _, target := range payloads {
			roundTrip(t, base, target, Options{BlockSize: 16})
			// And with automatic block size selection.
			roundTrip(t, base, target, Options{})
		}
	}

	// Empty signature serializes as zero blocks and round-trips.
	sig, err := BuildSignature(bytes.NewReader([]byte{}), 0, Options{BlockSize: 16})
	if err != nil {
		t.Fatal(err)
	}
	if len(sig.Blocks) != 0 || sig.BaseSize != 0 {
		t.Fatal("empty baseline must yield zero blocks")
	}
	var sb bytes.Buffer
	if _, err := sig.WriteTo(&sb); err != nil {
		t.Fatal(err)
	}
	sig2, err := ReadSignature(&sb)
	if err != nil {
		t.Fatal(err)
	}
	if len(sig2.Blocks) != 0 {
		t.Fatal("empty signature did not round-trip")
	}

	// File smaller than one block is one short tail block, fully literal on edit.
	small := []byte("short")
	roundTrip(t, small, []byte("shortX"), Options{BlockSize: 1024})
}

func TestIdenticalAndChangedContent(t *testing.T) {
	// Distinct blocks: repeating identical blocks would hash to the same
	// signature and legitimately alias to the first block index, which would
	// mask whether adjacent COPY runs are merged correctly.
	rng := rand.New(rand.NewSource(55))
	base := make([]byte, 10*200)
	rng.Read(base)

	// Identical content: delta must contain only COPY instructions.
	delta := roundTrip(t, base, base, Options{BlockSize: 10})
	_, _, ops, _ := parseDelta(t, delta)
	if len(ops) != 1 || ops[0].op != OpCopy || int(ops[0].count) != len(base)/10 {
		t.Fatalf("identical files should produce one COPY op, got %+v", ops)
	}

	// Completely different content of the same length must round-trip.
	other := make([]byte, len(base))
	rand.New(rand.NewSource(99)).Read(other)
	delta = roundTrip(t, base, other, Options{BlockSize: 10})
	_, _, ops, _ = parseDelta(t, delta)
	for _, op := range ops {
		if op.op == OpCopy {
			t.Fatal("unexpected COPY for entirely different content")
		}
	}
}

// ---- atomic file patching --------------------------------------------------

func TestPatchFileAtomic(t *testing.T) {
	dir := t.TempDir()
	basePath := filepath.Join(dir, "base.bin")
	destPath := filepath.Join(dir, "dest.bin")

	base := make([]byte, 12*1024+3)
	rand.New(rand.NewSource(13)).Read(base)
	if err := os.WriteFile(basePath, base, 0o644); err != nil {
		t.Fatal(err)
	}
	// Pre-existing destination that must be replaced, not truncated in place.
	if err := os.WriteFile(destPath, []byte("stale content"), 0o644); err != nil {
		t.Fatal(err)
	}

	target := append([]byte("PREFIX-"), base...)
	target = append(target, []byte("-SUFFIX")...)

	sig, err := BuildSignature(bytes.NewReader(base), int64(len(base)), Options{BlockSize: 4096})
	if err != nil {
		t.Fatal(err)
	}
	var delta bytes.Buffer
	if _, err := GenerateDelta(bytes.NewReader(target), sig, &delta); err != nil {
		t.Fatal(err)
	}

	bf, err := os.Open(basePath)
	if err != nil {
		t.Fatal(err)
	}
	if err := PatchFile(bytes.NewReader(delta.Bytes()), bf, destPath); err != nil {
		bf.Close()
		t.Fatal(err)
	}
	bf.Close()

	got, err := os.ReadFile(destPath)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(got, target) {
		t.Fatal("PatchFile produced wrong content")
	}

	// A rejected patch must leave the destination untouched and no temp files.
	wrong := append([]byte(nil), base...)
	wrong[0] ^= 0xFF
	wf, err := os.CreateTemp(dir, "wrong-*")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := wf.Write(wrong); err != nil {
		t.Fatal(err)
	}
	if _, err := wf.Seek(0, io.SeekStart); err != nil {
		t.Fatal(err)
	}
	err = PatchFile(bytes.NewReader(delta.Bytes()), wf, filepath.Join(dir, "never.bin"))
	wf.Close()
	if !errors.Is(err, ErrBaselineMismatch) {
		t.Fatalf("expected baseline mismatch, got %v", err)
	}
	entries, _ := os.ReadDir(dir)
	for _, e := range entries {
		if len(e.Name()) >= 10 && e.Name()[:10] == ".blocksync" {
			t.Fatalf("temporary patch file was not cleaned up: %s", e.Name())
		}
	}
}

func TestLargerFileStreamRoundTrip(t *testing.T) {
	base := make([]byte, 300*1024)
	rng := rand.New(rand.NewSource(21))
	rng.Read(base)
	target := append([]byte(nil), base...)
	// Scattered edits at arbitrary offsets.
	for _, off := range []int{0, 1, 7, 4095, 4096, 50000, len(target) - 2, len(target) - 1} {
		target[off] ^= 0x5A
	}
	target = append(target[:100000], append([]byte("INSERTED-CHUNK"), target[100000:]...)...)

	roundTrip(t, base, target, Options{BlockSize: 2048})
}
