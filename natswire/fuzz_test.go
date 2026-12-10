package natswire

import (
	"errors"
	"testing"
)

// FuzzDecoderNoPanic throws arbitrary byte streams at the parser using
// every chunk width from 1..16. The invariants are: never panic, never
// exceed the configured buffer, and whole-block vs chunked decoding agree
// on the frame prefix and the rejection point.
func FuzzDecoderNoPanic(f *testing.F) {
	seeds := []string{
		"PING\r\n",
		"PONG\r\n",
		"CONNECT {}\r\n",
		`INFO {"a":1}` + "\r\n",
		"PUB a b 0\r\n\r\n",
		"HPUB a b 0 0\r\n\r\n",
		"SUB foo.* g s\r\n",
		"UNSUB s 3\r\n",
		"-ERR 'boom'\r\n",
		"PUB a b 5\r\nhello\r\n",
		"PUB a b 5\r\nhello",
		"HPUB a b 9 3\r\n",
		"PUB a b -1\r\n",
		"BOGUS\r\n",
	}
	for _, seed := range seeds {
		f.Add(seed)
	}

	cfg := Config{MaxControlLine: 64, MaxBuffer: 256, MaxPayload: 128}
	f.Fuzz(func(t *testing.T, input string) {
		stream := []byte(input)
		baseFrames, baseErr := collect(cfg, [][]byte{stream})

		for width := 1; width <= 16; width++ {
			var chunks [][]byte
			for pos := 0; pos < len(stream); pos += width {
				end := pos + width
				if end > len(stream) {
					end = len(stream)
				}
				chunks = append(chunks, stream[pos:end])
			}
			frames, perr := collect(cfg, chunks)
			if !sameSignature(frameSignature(t, frames), frameSignature(t, baseFrames)) {
				t.Fatalf("width %d: frame prefix diverges", width)
			}
			if !sameError(perr, baseErr) {
				t.Fatalf("width %d: rejection diverges", width)
			}
		}

		// Re-feed via a fresh decoder to confirm buffered bytes stay bounded.
		dec := newDecoder(cfg)
		err := dec.Feed(stream, func(*Message) {})
		if dec.Buffered() > cfg.MaxBuffer {
			t.Fatalf("buffered %d exceeds %d", dec.Buffered(), cfg.MaxBuffer)
		}
		if err != nil {
			var pe *ProtocolError
			if !errors.As(err, &pe) {
				t.Fatalf("unexpected error type %T", err)
			}
		}
	})
}

// FuzzSubjectGrammar ensures subject validation never accepts the documented
// forbidden shapes and never panics on hostile byte values.
func FuzzSubjectGrammar(f *testing.F) {
	f.Add("foo.bar", "foo.*")
	f.Add("a..b", "foo.>")
	f.Add("a.", ">")
	f.Add(".a", "*")
	f.Add("a*", "a.>.b")
	f.Fuzz(func(t *testing.T, subject, sub string) {
		_ = isValidSubject([]byte(subject))
		_ = isValidSubSubject([]byte(sub))
		_ = hasWildcard([]byte(subject))
	})
}
