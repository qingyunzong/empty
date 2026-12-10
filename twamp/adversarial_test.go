package twamp

import (
	"bytes"
	"errors"
	"fmt"
	"math/rand"
	"testing"
)

// TestAdversarialMutationsNoPanic mutates every valid frame in every way that
// matters (truncation at each length, single-byte flips, appended garbage)
// and runs both the strict parsers and the streaming decoder.  The codec must
// return an error or a message but never panic.
func TestAdversarialMutationsNoPanic(t *testing.T) {
	frames := mustCanonicalMessages(t)
	profiles := []Profile{ProfileCanonical, ProfileServer, ProfileClient}

	runDecoder := func(data []byte, profile Profile) (panicked bool) {
		defer func() {
			if r := recover(); r != nil {
				panicked = true
				t.Errorf("Decoder(%v) panicked on %d bytes: %v\nframe=%x", profile, len(data), r, data)
			}
		}()
		dec := NewDecoder(bytes.NewReader(data), WithProfile(profile))
		for i := 0; i < 64; i++ {
			_, err := dec.Decode()
			if err != nil {
				break
			}
		}
		return false
	}

	for fi, frame := range frames {
		// Truncate at every length (including zero).
		for n := 0; n <= len(frame); n++ {
			cut := frame[:n]
			runParserNoPanic(t, fmt.Sprintf("frame%d-trunc-%d", fi, n), cut)
			for _, p := range profiles {
				runDecoder(cut, p)
			}
		}
		// Flip every byte to a few hostile values.
		for off := 0; off < len(frame); off++ {
			for _, val := range []byte{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0xFF, 0x80} {
				mut := append([]byte{}, frame...)
				mut[off] = val
				runParserNoPanic(t, fmt.Sprintf("frame%d-flip-%d-%02x", fi, off, val), mut)
				runDecoder(mut, ProfileCanonical)
			}
		}
		// Append arbitrary garbage.
		for _, extra := range [][]byte{{0x00}, {0xFF}, bytes.Repeat([]byte{0xAA}, 64), []byte("TWAMP")} {
			app := append(append([]byte{}, frame...), extra...)
			runParserNoPanic(t, fmt.Sprintf("frame%d-append", fi), app)
		}
	}

	// Random byte blobs of many lengths through all profiles.
	rng := rand.New(rand.NewSource(20261210))
	for n := 0; n < 256; n++ {
		data := make([]byte, n)
		_, _ = rng.Read(data)
		for _, p := range profiles {
			runDecoder(data, p)
		}
	}
}

func runParserNoPanic(t *testing.T, name string, b []byte) {
	t.Helper()
	defer func() {
		if r := recover(); r != nil {
			t.Errorf("parser %s panicked on %d bytes: %v\n%x", name, len(b), r, b)
		}
	}()
	_, _ = ParseServerGreeting(b)
	_, _ = ParseClientResponse(b)
	_, _ = ParseServerStart(b)
	_, _ = ParseRequestSession(b)
	_, _ = ParseAcceptSession(b)
	_, _ = ParseSessionControl(b)
}

// TestPromptPathologiesExplicit covers the five pathology classes called out
// in the task statement with focused assertions.
func TestPromptPathologiesExplicit(t *testing.T) {
	t.Run("mode bitmap conflict", func(t *testing.T) {
		base := mustCanonicalMessages(t)[1] // valid ClientResponse (mode 1)
		for _, bad := range []uint32{0, 1 | 2, 2 | 4, 1 | 2 | 4, 1 << 3, 0x80000000} {
			b := putU32(base, 12, bad)
			_, err := ParseClientResponse(b)
			if !errors.Is(err, ErrMode) {
				t.Errorf("client mode 0x%08x: want ErrMode, got %v", bad, err)
			}
		}
		g := mustCanonicalMessages(t)[0]
		for _, bad := range []uint32{0, 1 << 3, 0xFFFFFFFF} {
			b := putU32(g, 12, bad)
			_, err := ParseServerGreeting(b)
			if !errors.Is(err, ErrMode) {
				t.Errorf("greeting mode 0x%08x: want ErrMode, got %v", bad, err)
			}
		}
	})

	t.Run("encrypted plaintext length mismatch", func(t *testing.T) {
		// An encrypted-mode Client Response must still be exactly 176 bytes;
		// a frame claiming the same mode but carrying a shortened Token/IV
		// region is a length/truncation rejection.
		c, err := NewClientResponse(ModeEncrypted, []byte("k"),
			bytes.Repeat([]byte{0xAB}, 64), bytes.Repeat([]byte{0xCD}, 16))
		if err != nil {
			t.Fatal(err)
		}
		full := c.MustEncode(t)
		if _, err := ParseClientResponse(full); err != nil {
			t.Fatalf("valid encrypted response rejected: %v", err)
		}
		for _, n := range []int{175, 170, 160, 96, 56, 0} {
			_, err := ParseClientResponse(full[:n])
			if !errors.Is(err, ErrLength) {
				t.Errorf("encrypted frame cut to %d: want ErrLength, got %v", n, err)
			}
		}
		// A frame with extra trailing bytes is also rejected (no length prefix
		// means the fixed layout is the only delimiter).
		extra := append(full, 0x00)
		if _, err := ParseClientResponse(extra); !errors.Is(err, ErrLength) {
			t.Errorf("extended frame want ErrLength, got %v", err)
		}
	})

	t.Run("reserved zero fill nonzero", func(t *testing.T) {
		frames := mustCanonicalMessages(t)
		corruptions := []struct {
			frame int
			off   int
			want  error
		}{
			{0, 0, ErrReserved},  // greeting Unused
			{0, 55, ErrReserved}, // greeting trailing MBZ
			{1, 0, ErrReserved},  // client Unused
			{2, 0, ErrReserved},  // ServerStart MBZ prefix
			{2, 47, ErrReserved}, // ServerStart MBZ suffix
			{3, 1, ErrReserved},  // Request reserved byte
			{3, 90, ErrReserved}, // Request tail MBZ
			{4, 1, ErrReserved},  // Accept MBZ byte
			{4, 25, ErrReserved}, // Accept reserved region
			{5, 10, ErrReserved}, // Start MBZ region
			{6, 10, ErrReserved}, // Stop MBZ region
		}
		for _, c := range corruptions {
			b := mutate(frames[c.frame], c.off, 0x01)
			var err error
			switch c.frame {
			case 0:
				_, err = ParseServerGreeting(b)
			case 1:
				_, err = ParseClientResponse(b)
			case 2:
				_, err = ParseServerStart(b)
			case 3:
				_, err = ParseRequestSession(b)
			case 4:
				_, err = ParseAcceptSession(b)
			default:
				_, err = ParseSessionControl(b)
			}
			if !errors.Is(err, c.want) {
				t.Errorf("frame %d offset %d: want %v, got %v", c.frame, c.off, c.want, err)
			}
		}
	})

	t.Run("abnormal accept codes", func(t *testing.T) {
		for _, code := range []byte{6, 8, 42, 127, 128, 255} {
			ss := make([]byte, ServerStartSize)
			ss[15] = code
			if _, err := ParseServerStart(ss); !errors.Is(err, ErrAccept) {
				t.Errorf("ServerStart code %d: %v", code, err)
			}
			as := make([]byte, AcceptSessionSize)
			as[0] = code
			if _, err := ParseAcceptSession(as); !errors.Is(err, ErrAccept) {
				t.Errorf("AcceptSession code %d: %v", code, err)
			}
		}
	})

	t.Run("coalesced and truncated stream keeps boundaries", func(t *testing.T) {
		frames := mustCanonicalMessages(t)
		// Client profile: one handshake response, then two full session
		// commands coalesced, followed by a partial Stop command.
		stream := append([]byte{}, frames[1]...)   // ClientResponse
		stream = append(stream, frames[5]...)      // Start
		stream = append(stream, frames[6]...)      // Stop
		stream = append(stream, frames[6][:12]...) // partial Stop
		dec := NewDecoder(bytes.NewReader(stream), WithProfile(ProfileClient))
		h, err := dec.Decode()
		if err != nil || h.Kind() != KindClientResponse {
			t.Fatalf("handshake frame: %v %v", h, err)
		}
		m1, err := dec.Decode()
		if err != nil || m1.Kind() != KindStartSessions {
			t.Fatalf("first coalesced frame: %v %v", m1, err)
		}
		m2, err := dec.Decode()
		if err != nil || m2.Kind() != KindStopSessions {
			t.Fatalf("second coalesced frame: %v %v", m2, err)
		}
		_, err = dec.Decode()
		if !errors.Is(err, ErrTruncated) {
			t.Fatalf("partial frame want ErrTruncated, got %v", err)
		}
		if dec.Sticky() == nil {
			t.Fatal("truncation must be terminal")
		}
	})
}

// TestFuzzCorpusSeeds are deterministic hostile seeds exercised by the
// normal `go test` run as well.
func TestAdversarialSeedsDecoded(t *testing.T) {
	seeds := [][]byte{
		nil,
		{0x05},
		bytes.Repeat([]byte{0xff}, 112),
		bytes.Repeat([]byte{0x00}, 56),
		[]byte("TWAMP-CONTROL-FUZZ-SEED"),
	}
	for i, seed := range seeds {
		for _, p := range []Profile{ProfileCanonical, ProfileServer, ProfileClient} {
			dec := NewDecoder(bytes.NewReader(seed), WithProfile(p))
			_, _ = dec.DecodeAll()
		}
		_ = i
	}
}
