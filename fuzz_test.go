package openvpnframe_test

import (
	"testing"

	ovf "prescreen.local/ps-2bdb1f7495"
)

func fuzzSeed(spec ovf.ControlSpec) []byte {
	b, err := ovf.EncodeControl(spec)
	if err != nil {
		panic(err)
	}
	return b
}

// FuzzParseHeader feeds arbitrary bytes to the zero-allocation control
// header parser. The only acceptable outcome is a clean error or a
// self-consistent Header; a panic fails the fuzz target.
func FuzzParseHeader(f *testing.F) {
	valid := fuzzSeed(ovf.ControlSpec{
		Opcode: ovf.OpcodeAckV1, LocalSession: testSID(0x01), Sequence: 1,
		ACKs: []uint32{1, 2, 3}, RemoteSession: testSID(0x02),
	})
	maxAcks := make([]uint32, 255)
	for i := range maxAcks {
		maxAcks[i] = uint32(i)
	}
	maxFrame := fuzzSeed(ovf.ControlSpec{
		Opcode: ovf.OpcodeControlV1, LocalSession: testSID(0x03), Sequence: 9,
		ACKs: maxAcks, RemoteSession: testSID(0x04), Message: []byte("m"),
	})

	seeds := [][]byte{
		nil, {}, {0x38}, {0x38, 1, 2, 3, 4, 5, 6, 7, 8},
		valid, maxFrame,
		{0x38, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255},
		{0x78, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
		ovf.EncodeDataV2(0, testPeerSID(1), []byte("x"), nil),
	}
	for _, seed := range seeds {
		f.Add(seed)
	}

	f.Fuzz(func(t *testing.T, data []byte) {
		header, err := ovf.ParseHeader(data)
		if err != nil {
			return
		}
		if header.AckCount < 0 || header.AckCount > ovf.MaxAckCount {
			t.Fatalf("invalid AckCount %d", header.AckCount)
		}
		if len(header.AckRaw) != header.AckCount*4 {
			t.Fatalf("AckRaw len %d != %d", len(header.AckRaw), header.AckCount*4)
		}
		wantEnd := ovf.MinControlHeaderLen + header.AckCount*4
		if header.HeaderEnd != wantEnd || header.HeaderEnd > len(data) {
			t.Fatalf("HeaderEnd=%d want %d and <= len=%d", header.HeaderEnd, wantEnd, len(data))
		}
		for i := 0; i < header.AckCount; i++ {
			_ = header.AckID(i)
		}
		ids := header.AckIDs(nil)
		if len(ids) != header.AckCount {
			t.Fatalf("AckIDs len %d want %d", len(ids), header.AckCount)
		}
	})
}

// FuzzDecode exercises the full decoder under every auth-tail policy.
func FuzzDecode(f *testing.F) {
	seeds := [][]byte{
		nil, {}, {0x4b, 1, 2, 3, 4},
		fuzzSeed(ovf.ControlSpec{Opcode: ovf.OpcodeControlV1, LocalSession: testSID(1),
			Sequence: 1, RemoteSession: testSID(2), Message: []byte("abc")}),
	}
	for _, seed := range seeds {
		f.Add(seed)
	}
	f.Fuzz(func(t *testing.T, data []byte) {
		for _, authLen := range []int{0, 16, 20, 32} {
			opts := []ovf.Option{ovf.WithPermissiveOpcode()}
			if authLen > 0 {
				opts = append(opts, ovf.WithAuthTail(authLen))
			}
			frame, err := ovf.Decode(data, opts...)
			if err != nil {
				continue
			}
			if frame.HeaderEnd < 1 || frame.HeaderEnd > len(data) {
				t.Fatalf("HeaderEnd=%d out of range for len=%d", frame.HeaderEnd, len(data))
			}
			if authLen > 0 && len(frame.AuthTail) != authLen {
				t.Fatalf("AuthTail len=%d want %d", len(frame.AuthTail), authLen)
			}
			_ = frame.SignedPrefix()
			_ = frame.VerifyAuthTail([]byte("key"), ovf.SHA1New)
		}
	})
}

// FuzzValidator drives the full validation pipeline with a replay window.
func FuzzValidator(f *testing.F) {
	for _, seed := range [][]byte{
		nil,
		fuzzSeed(ovf.ControlSpec{Opcode: ovf.OpcodeAckV1, LocalSession: testSID(1),
			Sequence: 1, ACKs: []uint32{1}, RemoteSession: testSID(2)}),
		{0x38, 1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0, 1, 1, 0, 0, 0, 1, 9, 9, 9, 9, 9, 9, 9, 9},
	} {
		f.Add(seed)
	}
	f.Fuzz(func(t *testing.T, data []byte) {
		v := &ovf.Validator{
			AuthTailLength:   20,
			PermissiveOpcode: true,
			Replay:           ovf.NewReplayWindow(32),
		}
		frame, err := v.Validate(data)
		if err == nil && frame == nil {
			t.Fatal("Validate returned nil frame and nil error")
		}
	})
}
