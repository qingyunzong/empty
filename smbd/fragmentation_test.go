package smbd

import (
	"errors"
	"math/rand"
	"reflect"
	"testing"
)

// buildMixedStream returns a byte stream mixing negotiation and data
// transfer frames for the given role.
func buildMixedStream(t *testing.T, role Role, n int) []byte {
	t.Helper()
	var neg Frame
	if role == RoleInitiator {
		neg = validRequest()
	} else {
		neg = validResponse()
	}
	stream := mustMarshal(t, neg)
	rng := rand.New(rand.NewSource(42))
	for i := 0; i < n; i++ {
		payload := make([]byte, rng.Intn(512))
		rng.Read(payload)
		dt := &DataTransfer{
			CreditsRequested: uint16(rng.Intn(16)),
			CreditsGranted:   uint16(1 + rng.Intn(16)),
			Data:             payload,
		}
		if i%7 == 0 {
			dt.Flags = FlagResponseRequested
		}
		if i%5 == 0 {
			dt.Data = nil
			dt.RemainingDataLength = 0
		}
		stream = append(stream, mustMarshal(t, dt)...)
	}
	return stream
}

// feedInChunks feeds stream to a fresh decoder in the given chunk sizes
// and returns the decoded frames plus the terminal error (nil on clean
// completion after Close).
func feedInChunks(role Role, stream []byte, chunks []int) ([]Frame, error) {
	d := NewDecoder(role)
	var frames []Frame
	pos := 0
	for _, c := range chunks {
		if c <= 0 {
			c = 1
		}
		end := pos + c
		if end > len(stream) {
			end = len(stream)
		}
		fs, err := d.Feed(stream[pos:end])
		frames = append(frames, fs...)
		pos = end
		if err != nil {
			return frames, err
		}
		if pos >= len(stream) {
			break
		}
	}
	if pos < len(stream) {
		fs, err := d.Feed(stream[pos:])
		frames = append(frames, fs...)
		if err != nil {
			return frames, err
		}
	}
	return frames, d.Close()
}

func chunkings(stream []byte, rng *rand.Rand) [][]int {
	whole := []int{len(stream)}
	bytewise := make([]int, len(stream))
	for i := range bytewise {
		bytewise[i] = 1
	}
	random := make([]int, 0, 64)
	remaining := len(stream)
	for remaining > 0 {
		c := 1 + rng.Intn(97)
		if c > remaining {
			c = remaining
		}
		random = append(random, c)
		remaining -= c
	}
	return [][]int{whole, bytewise, random}
}

func TestFragmentationEquivalenceValidStream(t *testing.T) {
	for _, role := range []Role{RoleInitiator, RoleAcceptor} {
		stream := buildMixedStream(t, role, 200)
		rng := rand.New(rand.NewSource(7))
		var ref []Frame
		for i, chunks := range chunkings(stream, rng) {
			frames, err := feedInChunks(role, stream, chunks)
			if err != nil {
				t.Fatalf("role=%d chunking=%d: %v", role, i, err)
			}
			if i == 0 {
				ref = frames
				continue
			}
			if !reflect.DeepEqual(frames, ref) {
				t.Fatalf("role=%d chunking=%d: frame sequence differs", role, i)
			}
		}
		if len(ref) != 201 {
			t.Fatalf("role=%d: got %d frames, want 201", role, len(ref))
		}
	}
}

func TestFragmentationEquivalenceRejectionPoint(t *testing.T) {
	stream := buildMixedStream(t, RoleInitiator, 50)
	// Corrupt one data frame in the middle: zero out CreditsGranted.
	badAt := len(stream) / 2
	// Align to a frame boundary by scanning for the frame starting at or
	// after badAt via a reference decoder.
	d := NewDecoder(RoleInitiator)
	var offsets []int
	pos := 0
	for pos < len(stream) {
		_, n, err := d.parse(stream[pos:])
		if err != nil {
			t.Fatalf("reference parse: %v", err)
		}
		offsets = append(offsets, pos)
		pos += n
	}
	idx := 0
	for idx+1 < len(offsets) && offsets[idx+1] <= badAt {
		idx++
	}
	// CreditsGranted sits at offset+2 within a data frame header.
	corruptAt := offsets[idx+1] + 2
	stream[corruptAt] = 0
	stream[corruptAt+1] = 0

	rng := rand.New(rand.NewSource(99))
	var refFrames []Frame
	var refErr error
	for i, chunks := range chunkings(stream, rng) {
		frames, err := feedInChunks(RoleInitiator, stream, chunks)
		if !errors.Is(err, ErrCredits) {
			t.Fatalf("chunking=%d: err = %v, want ErrCredits", i, err)
		}
		if i == 0 {
			refFrames, refErr = frames, err
			continue
		}
		if !reflect.DeepEqual(frames, refFrames) || !errors.Is(err, refErr) {
			t.Fatalf("chunking=%d: rejection point differs", i)
		}
	}
	// Frames before the corrupted one must all have been delivered.
	if got, want := len(refFrames), idx+1; got != want {
		t.Fatalf("frames before rejection = %d, want %d", got, want)
	}
}
