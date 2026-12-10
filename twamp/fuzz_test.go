package twamp

import (
	"bytes"
	"testing"
)

// FuzzDecoder feeds arbitrary bytes through every profile.  The invariant is
// "no panic"; any protocol rejection is a normal result.
func FuzzDecoder(f *testing.F) {
	f.Add(fuzzSeedScript())
	f.Add([]byte{0x05, 0, 4, 0, 0, 0, 0, 1})
	f.Add(bytes.Repeat([]byte{0xFF}, 200))
	f.Add([]byte{0x02, 0, 0, 0, 0, 0, 0, 2})

	f.Fuzz(func(t *testing.T, data []byte) {
		for _, profile := range []Profile{ProfileCanonical, ProfileServer, ProfileClient} {
			func() {
				defer func() {
					if r := recover(); r != nil {
						t.Fatalf("Decoder profile %d panicked on %d bytes: %v", profile, len(data), r)
					}
				}()
				dec := NewDecoder(bytes.NewReader(data), WithProfile(profile))
				for i := 0; i < 128; i++ {
					_, err := dec.Decode()
					if err != nil {
						return
					}
				}
			}()
		}
		for _, b := range [][]byte{data} {
			func() {
				defer func() {
					if r := recover(); r != nil {
						t.Fatalf("parser panicked on %d bytes: %v", len(b), r)
					}
				}()
				_, _ = ParseServerGreeting(b)
				_, _ = ParseClientResponse(b)
				_, _ = ParseServerStart(b)
				_, _ = ParseRequestSession(b)
				_, _ = ParseAcceptSession(b)
				_, _ = ParseSessionControl(b)
			}()
		}
	})
}

func fuzzSeedScript() []byte {
	g, _ := NewServerGreeting(ModeUnauthenticated, bytes.Repeat([]byte{0x11}, 16), bytes.Repeat([]byte{0x22}, 16), 1000)
	c, _ := NewClientResponse(ModeUnauthenticated, nil, nil, nil)
	s, _ := NewServerStart(AcceptOK, nil, Timestamp{Seconds: 1})
	r, _ := NewRequestSession(IPVersion4, 40000, 862, []byte{10, 0, 0, 1}, []byte{10, 0, 0, 2}, Timestamp{Seconds: 1}, Timestamp{Seconds: 10})
	a, _ := NewAcceptSession(AcceptOK, 40001, bytes.Repeat([]byte{0x77}, 16), bytes.Repeat([]byte{0x88}, 16))
	st, _ := NewStartSessions(2, bytes.Repeat([]byte{0x99}, 16))
	sp, _ := NewStopSessions(2, bytes.Repeat([]byte{0x99}, 16))
	var out []byte
	for _, m := range []Message{g, c, s, r, a, st, sp} {
		b, _ := m.MarshalBinary()
		out = append(out, b...)
	}
	return out
}
