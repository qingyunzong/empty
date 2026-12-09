// Command ovpnframecheck is a minimal self-test and single-core throughput
// probe for the openvpnframe package. It is not required to use the library,
// but gives the detection-engine team a runnable acceptance check:
//
//	go run ./cmd/ovpnframecheck selftest
//	go run ./cmd/ovpnframecheck bench [packets]
package main

import (
	"errors"
	"fmt"
	"os"
	"runtime"
	"sync"
	"time"

	ovf "prescreen.local/ps-2bdb1f7495"
)

const targetPacketsPerSecond = 1_500_000

func main() {
	if len(os.Args) < 2 {
		usage()
		os.Exit(2)
	}

	switch os.Args[1] {
	case "selftest":
		os.Exit(runSelfTest())
	case "bench":
		n := 2_000_000
		if len(os.Args) > 2 {
			if _, err := fmt.Sscan(os.Args[2], &n); err != nil || n <= 0 {
				fmt.Fprintf(os.Stderr, "invalid packet count %q\n", os.Args[2])
				os.Exit(2)
			}
		}
		os.Exit(runBench(n))
	case "-h", "--help", "help":
		usage()
	default:
		fmt.Fprintf(os.Stderr, "unknown subcommand %q\n", os.Args[1])
		usage()
		os.Exit(2)
	}
}

func usage() {
	fmt.Fprintln(os.Stderr, "usage: ovpnframecheck <selftest|bench [packets]>")
}

func fail(format string, args ...any) int {
	fmt.Fprintf(os.Stderr, "SELFTEST FAIL: "+format+"\n", args...)
	return 1
}

func sampleFrame() []byte {
	local := ovf.SessionID{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08}
	remote := ovf.SessionID{0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01}
	frame, err := ovf.EncodeControl(ovf.ControlSpec{
		Opcode:        ovf.OpcodeAckV1,
		LocalSession:  local,
		Sequence:      42,
		ACKs:          []uint32{39, 40, 41, 42},
		RemoteSession: remote,
	})
	if err != nil {
		panic(err)
	}
	return frame
}

func runSelfTest() int {
	frame := sampleFrame()

	header, err := ovf.ParseHeader(frame)
	if err != nil {
		return fail("ParseHeader: %v", err)
	}
	if header.Opcode != ovf.OpcodeAckV1 || header.AckCount != 4 ||
		header.Sequence != 42 || header.AckID(3) != 42 {
		return fail("unexpected header: %+v", header)
	}

	// Attack 1: ACK count overruns the buffer.
	overrun := make([]byte, 64)
	overrun[0] = ovf.FirstByte(ovf.OpcodeControlV1, 0)
	overrun[13] = 255
	if _, err := ovf.ParseHeader(overrun); !errors.Is(err, ovf.ErrShortAckArray) {
		return fail("ACK overrun returned %v, want ErrShortAckArray", err)
	}

	// Attack 2: non-zero ACK array with the remote session ID cut.
	if _, err := ovf.ParseHeader(frame[:len(frame)-1]); !errors.Is(err, ovf.ErrShortRemoteSession) {
		return fail("missing remote session returned %v, want ErrShortRemoteSession", err)
	}

	// Attack 3: truncated HMAC tail must reject and not advance replay.
	replay := ovf.NewReplayWindow(64)
	validator := &ovf.Validator{AuthTailLength: ovf.AuthLenSHA1, Replay: replay}
	tailed := append(append([]byte{}, frame...), make([]byte, ovf.AuthLenSHA1)...)
	if _, err := validator.Validate(tailed); err != nil {
		return fail("valid tailed frame rejected: %v", err)
	}
	if _, err := validator.Validate(tailed); !errors.Is(err, ovf.ErrReplay) {
		return fail("duplicate sequence returned %v, want ErrReplay", err)
	}
	if _, err := validator.Validate(tailed[:len(tailed)-1]); !errors.Is(err, ovf.ErrTruncatedAuthTail) {
		return fail("truncated HMAC returned %v, want ErrTruncatedAuthTail", err)
	}

	// Concurrent smoke against the shared read-only frame.
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 8; goroutine++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 20000; i++ {
				if _, err := ovf.ParseHeader(frame); err != nil {
					panic(err)
				}
			}
		}()
	}
	wg.Wait()

	fmt.Println("ovpnframecheck selftest OK: opcode layout, ACK closure, session boundaries,")
	fmt.Println("HMAC-tail truncation gate and replay pipeline all behaved correctly.")
	return 0
}

func runBench(packets int) int {
	runtime.GOMAXPROCS(1) // single-core measurement per the acceptance criterion
	frame := sampleFrame()

	for i := 0; i < 100000; i++ {
		if _, err := ovf.ParseHeader(frame); err != nil {
			fmt.Fprintf(os.Stderr, "warmup decode error: %v\n", err)
			return 1
		}
	}

	var sink uint32
	start := time.Now()
	for i := 0; i < packets; i++ {
		header, err := ovf.ParseHeader(frame)
		if err != nil {
			fmt.Fprintf(os.Stderr, "decode error: %v\n", err)
			return 1
		}
		sink = header.AckID(0)
	}
	elapsed := time.Since(start)
	parseOpsPerSec := float64(packets) / elapsed.Seconds()

	var reused ovf.Frame
	for i := 0; i < 100000; i++ {
		if err := ovf.DecodeInto(frame, &reused); err != nil {
			fmt.Fprintf(os.Stderr, "warmup DecodeInto error: %v\n", err)
			return 1
		}
	}
	start = time.Now()
	for i := 0; i < packets; i++ {
		if err := ovf.DecodeInto(frame, &reused); err != nil {
			fmt.Fprintf(os.Stderr, "DecodeInto error: %v\n", err)
			return 1
		}
		sink = reused.Sequence
	}
	elapsedInto := time.Since(start)
	intoOpsPerSec := float64(packets) / elapsedInto.Seconds()

	fmt.Printf("ParseHeader   : %d packets in %s = %8.0f pkt/s (%6.2f M/s)\n",
		packets, elapsed.Round(time.Microsecond), parseOpsPerSec, parseOpsPerSec/1e6)
	fmt.Printf("DecodeInto    : %d packets in %s = %8.0f pkt/s (%6.2f M/s, reused Frame)\n",
		packets, elapsedInto.Round(time.Microsecond), intoOpsPerSec, intoOpsPerSec/1e6)
	fmt.Printf("single-core target %d pkt/s (ParseHeader): ", targetPacketsPerSecond)
	if parseOpsPerSec >= targetPacketsPerSecond {
		fmt.Println("PASS")
	} else {
		fmt.Println("FAIL")
	}
	_ = sink
	return 0
}
