package rmcp_test

import (
	"bytes"
	"math/rand"
	"net"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-0ba8249898/rmcp"
)

// TestConcurrentParseHammer exercises the stateless parser from many goroutines
// against shared immutable valid bytes and fresh adversarial mutations. Run
// under `go test -race` to verify there is no data race or panic.
func TestConcurrentParseHammer(t *testing.T) {
	validASF := asfPingGolden
	validAuth := buildAuthenticatedSample(t)
	validOpen := mustBuildOpenSession(t)

	const goroutines = 16
	const iterations = 120
	var wg sync.WaitGroup
	wg.Add(goroutines)

	for g := 0; g < goroutines; g++ {
		go func(seed int64) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(seed))
			for i := 0; i < iterations; i++ {
				// Shared immutable slices parsed concurrently (read-only).
				if _, err := rmcp.ParseDatagram(validASF); err != nil {
					t.Errorf("shared ASF parse: %v", err)
					return
				}
				if _, err := rmcp.ParseDatagram(validAuth, rmcp.WithIntegrityTagLength(12)); err != nil {
					t.Errorf("shared auth parse: %v", err)
					return
				}
				if _, err := rmcp.ParseDatagram(validOpen); err != nil {
					t.Errorf("shared open parse: %v", err)
					return
				}

				// Fresh random/mutated buffers; errors are expected, panics are not.
				mut := mutateCopy(validAuth, rng)
				_, _ = rmcp.Parse(mut, rmcp.WithIntegrityTagLength(12))
				_, _ = rmcp.Parse(mut)

				noise := make([]byte, rng.Intn(80))
				_, _ = rng.Read(noise)
				_, _ = rmcp.Parse(noise)

				// Each goroutine owns its builder and output buffer.
				raw, err := (&rmcp.Builder{
					Sequence:       byte(rng.Intn(256)),
					PayloadType:    rmcp.PayloadIPMI,
					Authenticated:  rng.Intn(2) == 0,
					Encrypted:      rng.Intn(2) == 0,
					SessionID:      rng.Uint32(),
					SequenceNumber: rng.Uint32(),
					Body:           bytes.Repeat([]byte{byte(rng.Intn(256))}, rng.Intn(33)*16),
					IntegrityTag:   bytes.Repeat([]byte{byte(rng.Intn(256))}, 12),
				}).Build(rmcp.WithIntegrityTagLength(12))
				if err == nil {
					if _, perr := rmcp.Parse(raw, rmcp.WithIntegrityTagLength(12)); perr != nil {
						t.Errorf("concurrent built packet failed validation: %v", perr)
						return
					}
				}
			}
		}(int64(g + 1))
	}
	wg.Wait()
}

// TestConcurrentSharedConfigAndCodeOf ensures option/config handling and error
// classification are race-free under concurrent use.
func TestConcurrentSharedConfig(t *testing.T) {
	cfg := rmcp.DefaultConfig()
	opts := []rmcp.Option{rmcp.WithIntegrityTagLength(12), rmcp.WithConfidentialityBlockSize(16)}
	var wg sync.WaitGroup
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 200; i++ {
				_ = cfg
				_, _ = rmcp.Parse(asfPingGolden, opts...)
				_ = rmcp.CodeOf(rmcp.ErrMalformed)
			}
		}()
	}
	wg.Wait()
}

// TestUDPConcurrentParse runs a real loopback UDP fan-in: many senders push
// valid and malformed RMCP datagrams while one server goroutine parses them.
// It is skipped when the sandbox forbids loopback sockets.
func TestUDPConcurrentParse(t *testing.T) {
	pc, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		t.Skipf("udp loopback listen unavailable: %v", err)
	}
	defer pc.Close()

	client, err := net.Dial("udp", pc.LocalAddr().String())
	if err != nil {
		t.Skipf("udp loopback dial unavailable: %v", err)
	}
	defer client.Close()

	serverDone := make(chan struct{})
	var serverWg sync.WaitGroup
	serverWg.Add(1)
	go func() {
		defer serverWg.Done()
		buf := make([]byte, 65535)
		for {
			n, _, err := pc.ReadFrom(buf)
			if err != nil {
				close(serverDone)
				return
			}
			payload := append([]byte(nil), buf[:n]...)
			_, _ = rmcp.ParseDatagram(payload, rmcp.WithIntegrityTagLength(12))
		}
	}()

	valid := [][]byte{asfPingGolden, buildAuthenticatedSample(t), mustBuildOpenSession(t)}
	var sendWg sync.WaitGroup
	for g := 0; g < 8; g++ {
		sendWg.Add(1)
		go func(seed int) {
			defer sendWg.Done()
			rng := rand.New(rand.NewSource(int64(seed)))
			for i := 0; i < 40; i++ {
				var pkt []byte
				switch rng.Intn(3) {
				case 0:
					pkt = valid[rng.Intn(len(valid))]
				case 1:
					pkt = mutateCopy(valid[rng.Intn(len(valid))], rng)
				default:
					pkt = make([]byte, rng.Intn(120))
					_, _ = rng.Read(pkt)
				}
				_, _ = client.Write(pkt)
			}
		}(g)
	}
	sendWg.Wait()

	// Give the server a moment to drain, then close to stop the reader.
	time.Sleep(250 * time.Millisecond)
	_ = pc.Close()
	select {
	case <-serverDone:
	case <-time.After(5 * time.Second):
		t.Fatal("server goroutine did not exit after close")
	}
	serverWg.Wait()
}

func mustBuildOpenSession(t *testing.T) []byte {
	t.Helper()
	raw, err := (&rmcp.Builder{
		PayloadType: rmcp.PayloadOpenSessionRequest,
		Body:        bytes.Repeat([]byte{0x00}, 24),
	}).Build()
	if err != nil {
		t.Fatalf("build open session: %v", err)
	}
	return raw
}

func mutateCopy(in []byte, rng *rand.Rand) []byte {
	out := append([]byte(nil), in...)
	if len(out) == 0 {
		return out
	}
	for i := 0; i < rng.Intn(4)+1; i++ {
		pos := rng.Intn(len(out))
		switch rng.Intn(3) {
		case 0:
			out[pos] = byte(rng.Intn(256))
		case 1:
			out[pos] ^= 0xff
		case 2:
			// Flip a length-ish region by truncating occasionally.
			if pos > 4 && rng.Intn(2) == 0 && len(out) > 5 {
				out = out[:len(out)-rng.Intn(minInt(8, len(out)-4))]
			}
		}
	}
	return out
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}
