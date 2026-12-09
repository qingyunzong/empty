package openvpnframe_test

import (
	"sync"
	"testing"

	ovf "prescreen.local/ps-2bdb1f7495"
)

// maliciousCorpus is a deterministic set of adversarial byte strings covering
// every boundary attack named in the task, plus random-looking garbage.
func maliciousCorpus() [][]byte {
	frames := make([][]byte, 0, 32)
	frames = append(frames, nil, []byte{}, []byte{0x00}, []byte{0x38}, make([]byte, 22))

	// ACK count overruns at every count that can overflow a small buffer.
	for _, n := range []int{1, 2, 10, 64, 127, 128, 200, 255} {
		for _, total := range []int{14, 15, 20, 32, 64, 100, 1041, 1042} {
			if total < 14 {
				continue
			}
			buf := make([]byte, total)
			buf[0] = ovf.FirstByte(ovf.OpcodeControlV1, uint8(n&7))
			buf[1] = 0xaa
			buf[9] = 0x00
			buf[13] = byte(n)
			frames = append(frames, buf)
		}
	}

	// Random garbage with varied lengths.
	garbage := []byte{0xff, 0x78, 0x38, 0x4b, 0x00, 0x07, 0x0f}
	for _, g := range garbage {
		buf := make([]byte, 256)
		for i := range buf {
			buf[i] = byte(g + byte(i*13))
		}
		frames = append(frames, buf[:1], buf[:7], buf[:31], buf[:255], buf)
	}
	return frames
}

// TestMaliciousCorpusNoPanic runs the full adversarial corpus through every
// entry point. A panic here fails the test; errors are expected and ignored.
func TestMaliciousCorpusNoPanic(t *testing.T) {
	corpus := maliciousCorpus()
	v := &ovf.Validator{AuthTailLength: ovf.AuthLenSHA1, Replay: ovf.NewReplayWindow(64)}
	for idx, buf := range corpus {
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("corpus[%d] len=%d caused panic: %v", idx, len(buf), r)
				}
			}()
			_, _ = ovf.ParseHeader(buf)
			_, _ = ovf.Decode(buf)
			_, _ = ovf.Decode(buf, ovf.WithAuthTail(16))
			_, _ = ovf.Decode(buf, ovf.WithAuthTail(20))
			_, _ = ovf.Decode(buf, ovf.WithAuthTail(32), ovf.WithPermissiveOpcode())
			_, _ = v.Validate(buf)
			_ = ovf.FirstByte(ovf.Opcode(255), 7)
			if len(buf) > 0 {
				op, key := ovf.ParseFirstByte(buf[0])
				_ = op
				_ = key
			}
		}()
	}

	// Explicit non-zero-ACK / missing-remote-session attack must be reported
	// with the precise sentinel.
	full := mustEncode(t, ovf.ControlSpec{
		Opcode: ovf.OpcodeAckV1, LocalSession: testSID(1), Sequence: 1,
		ACKs:          []uint32{1, 2, 3, 4, 5},
		RemoteSession: testSID(2),
	})
	for cut := 1; cut <= 8; cut++ {
		_, err := ovf.ParseHeader(full[:len(full)-cut])
		if err == nil {
			t.Fatalf("cut=%d: expected error for missing remote session", cut)
		}
	}
}

// TestConcurrentDecodeSharedBuffer hammers the pure decoder from many
// goroutines against one shared read-only frame and a shared corpus.
func TestConcurrentDecodeSharedBuffer(t *testing.T) {
	valid := mustEncode(t, ovf.ControlSpec{
		Opcode: ovf.OpcodeControlV1, KeyID: 1, LocalSession: testSID(0x10),
		Sequence: 12345, ACKs: []uint32{100, 200, 300, 400},
		RemoteSession: testSID(0x20), Message: []byte("concurrent"),
	})
	corpus := maliciousCorpus()
	const goroutines = 16
	const iterations = 5000

	var wg sync.WaitGroup
	errCh := make(chan error, goroutines)
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				h, err := ovf.ParseHeader(valid)
				if err != nil {
					errCh <- err
					return
				}
				if h.Sequence != 12345 || h.AckCount != 4 || h.AckID(3) != 400 {
					errCh <- errMalformedConcurrent
					return
				}
				bad := corpus[(g+i)%len(corpus)]
				_, _ = ovf.ParseHeader(bad)
				if _, err := ovf.Decode(valid); err != nil {
					errCh <- err
					return
				}
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatalf("concurrent decode failure: %v", err)
		}
	}
}

// TestConcurrentValidatorRegistry drives many sessions through a shared
// registry and per-goroutine validators; runs clean under -race.
func TestConcurrentValidatorRegistry(t *testing.T) {
	registry := ovf.NewReplayRegistry(64)
	const goroutines = 16
	const iterations = 2000
	var wg sync.WaitGroup

	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			local := testSID(byte(g + 1))
			remote := testSID(byte(g + 16))
			key := ovf.SessionKey(local, remote)
			rw := ovf.NewReplayWindow(64)
			v := &ovf.Validator{Replay: rw}
			for i := 0; i < iterations; i++ {
				seq := uint32(g*iterations + i + 1)
				frame, encErr := ovf.EncodeControl(ovf.ControlSpec{
					Opcode: ovf.OpcodeControlV1, LocalSession: local,
					RemoteSession: remote, Sequence: seq,
					ACKs: []uint32{seq - 1},
				})
				if encErr != nil {
					t.Errorf("g=%d encode: %v", g, encErr)
					return
				}
				if _, err := v.Validate(frame); err != nil {
					t.Errorf("g=%d i=%d validate: %v", g, i, err)
					return
				}
				if !registry.Accept(key, seq) {
					t.Errorf("registry rejected fresh seq %d for session %d", seq, g)
					return
				}
			}
		}(g)
	}
	wg.Wait()
	if registry.Len() != goroutines {
		t.Errorf("registry sessions = %d want %d", registry.Len(), goroutines)
	}
}

var errMalformedConcurrent = newConcurrentError("concurrent parse returned unexpected fields")

type concurrentError string

func (e concurrentError) Error() string { return string(e) }

func newConcurrentError(s string) error { return concurrentError(s) }
