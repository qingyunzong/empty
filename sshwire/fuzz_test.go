package sshwire

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math/big"
	"testing"
)

// referenceResult is the output of the independent one-shot reference parser.
type referenceResult struct {
	versionSeen bool
	payloads    [][]byte
	paddings    [][]byte
	seqs        []uint32
	errKind     error // nil, ErrTruncated or a structural sentinel
	errOffset   int64
}

// referenceParse is an intentionally independent, simple implementation used
// as a differential oracle for the streaming Reader. binaryOnly mirrors the
// reader mode; in version mode the reference runs the same line-state rules.
func referenceParse(data []byte, blockSize, maxPacket int, binaryOnly bool) referenceResult {
	res := referenceResult{}
	pos := 0
	if !binaryOnly {
		for {
			lf := bytes.IndexByte(data[pos:], '\n')
			if lf < 0 {
				if len(data)-pos > MaxVersionLine {
					return referenceResult{errKind: ErrVersionTooLong}
				}
				return referenceResult{errKind: ErrTruncated}
			}
			lineEnd := pos + lf + 1
			if lineEnd > MaxVersionLine {
				return referenceResult{errKind: ErrVersionTooLong}
			}
			line := data[pos : lineEnd-1]
			if len(line) > 0 && line[len(line)-1] == '\r' {
				line = line[:len(line)-1]
			}
			pos = lineEnd
			if !hasPrefixSSH(line) {
				continue // compatibility pre-banner lines are skipped
			}
			if _, err := parseVersion(line); err != nil {
				return referenceResult{errKind: ErrMalformedVersion}
			}
			res.versionSeen = true
			break
		}
	}
	var seq uint32
	for pos < len(data) {
		if len(data)-pos < 4 {
			res.errKind = ErrTruncated
			return res
		}
		pl := binary.BigEndian.Uint32(data[pos:])
		if pl&0x80000000 != 0 || pl > uint32(maxPacket) {
			res.errKind = ErrPacketTooLong
			res.errOffset = int64(pos)
			return res
		}
		packetLen := int(pl)
		// Structural header defects are evaluated as soon as the 4-byte
		// header is available, before truncation of the body, mirroring the
		// streaming state machine.
		if packetLen < 5 {
			res.errKind = ErrBadPaddingLength
			res.errOffset = int64(pos)
			return res
		}
		total := 4 + packetLen
		if len(data)-pos < total {
			res.errKind = ErrTruncated
			return res
		}
		padLen := int(data[pos+4])
		if padLen < 4 || padLen >= packetLen {
			res.errKind = ErrBadPaddingLength
			res.errOffset = int64(pos)
			return res
		}
		if blockSize > 1 && total%blockSize != 0 {
			res.errKind = ErrBadBlockSize
			res.errOffset = int64(pos)
			return res
		}
		payloadLen := packetLen - padLen - 1
		payload := data[pos+5 : pos+5+payloadLen]
		padding := data[pos+5+payloadLen : pos+4+packetLen]
		cp1 := append([]byte(nil), payload...)
		cp2 := append([]byte(nil), padding...)
		res.payloads = append(res.payloads, cp1)
		res.paddings = append(res.paddings, cp2)
		res.seqs = append(res.seqs, seq)
		seq++
		pos += total
	}
	// A fully consumed stream is a clean stop (nil); any residue means an
	// incomplete frame was pending.
	if pos != len(data) {
		res.errKind = ErrTruncated
	}
	return res
}

// FuzzStreamingEquivalence feeds the same byte stream through the streaming
// Reader under many adversarial chunkings and through the independent
// reference parser; both must agree on every payload, padding slice,
// sequence number and the terminal error class.
func FuzzStreamingEquivalence(f *testing.F) {
	seeds := [][]byte{
		[]byte("SSH-2.0-seed\r\n"),
	}
	// Valid multi-packet seed with two aligned packets.
	good := append([]byte("SSH-2.0-seed\r\n"), buildFrame([]byte{MsgKEXInit, 9, 9}, 8)...)
	good = append(good, buildFrame([]byte{MsgNewKeys}, 8)...)
	seeds = append(seeds, good)
	seeds = append(seeds, buildFrame([]byte{1, 2, 3}, 1))
	seeds = append(seeds, append(buildFrame([]byte{1}, 8), 0, 0)) // truncated tail
	seeds = append(seeds, bytes.Repeat([]byte{'A'}, 260))
	seeds = append(seeds, []byte{0x00, 0x00, 0x00, 0x03, 0x02, 0x00, 0x00})
	for _, s := range seeds {
		f.Add(s, 8, 3)
		f.Add(s, 1, 1)
	}

	f.Fuzz(func(t *testing.T, data []byte, blockSize int, chunkSeed int) {
		if blockSize < 1 || blockSize > 64 {
			blockSize = 1
		}
		binaryOnly := !bytes.HasPrefix(data, []byte("SSH-"))
		opts := []Option{WithBlockSize(blockSize), WithMaxPacketLength(MaxPacketLength), WithBufferSize(64)}
		if binaryOnly {
			opts = append(opts, WithBinaryOnly())
		}
		ref := referenceParse(data, blockSize, int(MaxPacketLength), binaryOnly)

		chunkings := []int{1, 2, 3, 7, 64, len(data) + 1}
		if chunkSeed%2 == 0 {
			chunkings = append(chunkings, 1)
		}
		for _, maxChunk := range chunkings {
			r, err := NewReader(opts...)
			if err != nil {
				t.Fatal(err)
			}
			streaming := drainStream(r, data, maxChunk)
			if !resultsEqual(ref, streaming) {
				t.Fatalf("mismatch block=%d chunk=%d\nref=%+v\ngot=%+v\nstream=%x",
					blockSize, maxChunk, ref, streaming, data)
			}
		}
	})
}

type streamResult struct {
	versionSeen bool
	payloads    [][]byte
	paddings    [][]byte
	seqs        []uint32
	errKind     error
}

func drainStream(r *Reader, data []byte, maxChunk int) (out streamResult) {
	defer func() {
		if v, ok := r.Version(); ok && v.Raw != "" {
			out.versionSeen = true
		}
	}()
	pos := 0
	if maxChunk < 1 {
		maxChunk = 1
	}
	for pos < len(data) {
		n := maxChunk
		if rem := len(data) - pos; n > rem {
			n = rem
		}
		if _, err := r.Write(data[pos : pos+n]); err != nil {
			out.errKind = classify(err)
			return out
		}
		pos += n
		for {
			pk, err := r.NextPacket()
			if err != nil {
				if errors.Is(err, ErrTruncated) {
					break
				}
				out.errKind = classify(err)
				return out
			}
			if v, ok := r.Version(); ok && v.Raw != "" {
				out.versionSeen = true
			}
			out.payloads = append(out.payloads, append([]byte(nil), pk.Payload...))
			out.paddings = append(out.paddings, append([]byte(nil), pk.Padding...))
			out.seqs = append(out.seqs, pk.Sequence)
		}
	}
	if out.errKind == nil && r.Buffered() > 0 {
		if _, err := r.NextPacket(); err != nil {
			out.errKind = classify(err)
		}
	}
	return out
}

func classify(err error) error {
	for _, kind := range []error{
		ErrVersionTooLong, ErrMalformedVersion, ErrPacketTooLong,
		ErrBadPaddingLength, ErrBadBlockSize, ErrTruncated,
	} {
		if errors.Is(err, kind) {
			return kind
		}
	}
	return err
}

func resultsEqual(ref referenceResult, got streamResult) bool {
	if !errors.Is(ref.errKind, got.errKind) && !(ref.errKind == nil && got.errKind == nil) {
		return false
	}
	if ref.versionSeen != got.versionSeen {
		return false
	}
	if len(ref.payloads) != len(got.payloads) {
		return false
	}
	for i := range ref.payloads {
		if !bytes.Equal(ref.payloads[i], got.payloads[i]) ||
			!bytes.Equal(ref.paddings[i], got.paddings[i]) ||
			ref.seqs[i] != got.seqs[i] {
			return false
		}
	}
	return true
}

// FuzzMPIntRoundTrip checks canonical encode/decode against math/big for
// arbitrary signed magnitudes.
func FuzzMPIntRoundTrip(f *testing.F) {
	f.Add([]byte{0x01}, true)
	f.Add([]byte{0x80}, false)
	f.Add([]byte{0xab, 0xcd}, true)
	f.Fuzz(func(t *testing.T, mag []byte, negative bool) {
		if len(mag) > 1024 {
			mag = mag[:1024]
		}
		origNeg := negative
		if negative && len(mag) == 0 {
			negative = false
		}
		enc, err := AppendMPInt(nil, mag, negative)
		if err != nil {
			return
		}
		got := NewCursor(enc).BigMPInt()
		minMag := mag
		for len(minMag) > 1 && minMag[0] == 0 {
			minMag = minMag[1:]
		}
		zero := len(minMag) == 0 || (len(minMag) == 1 && minMag[0] == 0)
		want := big.NewInt(0)
		if !zero {
			want.SetBytes(minMag)
			if negative {
				want.Neg(want)
			}
		}
		if got.Cmp(want) != 0 {
			t.Fatalf("big mismatch %v vs %v (enc %x)", got, want, enc)
		}
		gotMag, gotNeg, err := NewCursor(enc).MPInt()
		if err != nil {
			t.Fatal(err)
		}
		if gotNeg != negative {
			t.Fatalf("sign: got %v want %v (origNeg=%v zero=%v)", gotNeg, negative, origNeg, zero)
		}
		if zero {
			minMag = nil
		}
		if zero != (len(gotMag) == 0) {
			t.Fatalf("nil mag: %x", gotMag)
		}
		if minMag != nil && !bytes.Equal(gotMag, minMag) {
			t.Fatalf("mag %x want %x", gotMag, minMag)
		}
	})
}

// FuzzKEXInit builds a syntactically valid KEXINIT from fuzz tokens and
// ensures strict round-tripping plus rejection of truncated variants.
func FuzzKEXInit(f *testing.F) {
	f.Add([]byte("aes128-ctr"), []byte("hmac-sha2"), byte(1))
	f.Fuzz(func(t *testing.T, alg, mac []byte, flag byte) {
		if len(alg) == 0 || len(alg) > 200 || bytes.IndexByte(alg, ',') >= 0 ||
			!validNameToken(alg) || !validNameToken(mac) && len(mac) > 0 {
			return
		}
		cookie := bytes.Repeat([]byte{0x07}, 16)
		payload := []byte{MsgKEXInit}
		payload = AppendString(payload, cookie)
		lists := [][]byte{alg, []byte("ssh-ed25519"), alg, alg, mac, mac,
			[]byte("none"), []byte("none"), nil, nil}
		for _, l := range lists {
			payload = AppendString(payload, l)
		}
		payload = AppendBool(payload, flag != 0)
		payload = AppendUint32(payload, 0)
		k, err := ParseKEXInit(payload)
		if err != nil {
			t.Fatal(err)
		}
		if string(k.KEXAlgorithms[0]) != string(alg) {
			t.Fatal("round trip mismatch")
		}
		if _, err := ParseKEXInit(payload[:len(payload)-1]); !errors.Is(err, ErrTruncated) {
			t.Fatalf("truncation not detected: %v", err)
		}
	})
}

// FuzzChannelControl round-trips channel EOF/CLOSE/WINDOW frames built from
// fuzzed integers and checks truncation handling.
func FuzzChannelControl(f *testing.F) {
	f.Add(uint32(1), uint32(2), byte(96))
	f.Fuzz(func(t *testing.T, recipient, window uint32, msgType byte) {
		switch msgType {
		case MsgChannelEOF, MsgChannelClose:
			p := []byte{msgType}
			p = AppendUint32(p, recipient)
			m, err := ParseChannelControl(p)
			if err != nil || m.Recipient != recipient {
				t.Fatalf("eof/close: %v %+v", err, m)
			}
		case MsgChannelWindow:
			p := []byte{msgType}
			p = AppendUint32(p, recipient)
			p = AppendUint32(p, window)
			m, err := ParseChannelControl(p)
			if err != nil || m.Recipient != recipient || m.BytesToAdd != window {
				t.Fatalf("window: %v", err)
			}
		default:
			return
		}
	})
}
