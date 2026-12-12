package ply

import (
	"bytes"
	"errors"
	"fmt"
	"math"
	"math/rand"
	"strings"
	"sync"
	"testing"
)

func TestMalformedHeaders(t *testing.T) {
	cases := map[string]string{
		"missing magic":             "notply\nformat binary_little_endian 1.0\nend_header\n",
		"missing format":            "ply\nelement vertex 1\nproperty float x\nend_header\n",
		"unknown keyword":           "ply\nformat binary_little_endian 1.0\nmystery token\nelement vertex 1\nend_header\n",
		"ascii unsupported":         "ply\nformat ascii 1.0\nelement vertex 0\nend_header\n",
		"property before element":   "ply\nformat binary_little_endian 1.0\nproperty float x\nend_header\n",
		"duplicate element":         "ply\nformat binary_little_endian 1.0\nelement vertex 1\nelement vertex 2\nend_header\n",
		"duplicate property":        "ply\nformat binary_little_endian 1.0\nelement vertex 1\nproperty float x\nproperty uchar x\nend_header\n",
		"invalid list declaration":  "ply\nformat binary_little_endian 1.0\nelement face 1\nproperty list uchar int\nend_header\n",
		"float list count":          "ply\nformat binary_little_endian 1.0\nelement face 1\nproperty list float int indices\nend_header\n",
		"blank line":                "ply\n\nformat binary_little_endian 1.0\nend_header\n",
		"repeated format":           "ply\nformat binary_little_endian 1.0\nformat binary_big_endian 1.0\nend_header\n",
		"trailing end_header token": "ply\nformat binary_little_endian 1.0\nend_header now\n",
		"unknown type":              "ply\nformat binary_little_endian 1.0\nelement vertex 1\nproperty fp16 x\nend_header\n",
		"no end header":             "ply\nformat binary_little_endian 1.0\n",
		"non-numeric count":         "ply\nformat binary_little_endian 1.0\nelement vertex many\nend_header\n",
	}
	for name, text := range cases {
		t.Run(name, func(t *testing.T) {
			_, err := collectTokens(strings.NewReader(text))
			if err == nil {
				t.Fatal("expected rejection")
			}
			if !errors.Is(err, ErrMalformed) && !errors.Is(err, ErrTruncated) &&
				!errors.Is(err, ErrUnsupportedFormat) {
				t.Fatalf("unclassified error: %v", err)
			}
		})
	}
}

func TestBOMRejected(t *testing.T) {
	good := encodeSample(t, sampleHeader(FormatBinaryLittleEndian))
	withBOM := append([]byte{0xEF, 0xBB, 0xBF}, good...)
	_, err := collectTokens(bytes.NewReader(withBOM))
	if !errors.Is(err, ErrMalformed) {
		t.Fatalf("expected malformed BOM error, got %v", err)
	}
}

func TestDeclaredOverflowRejected(t *testing.T) {
	text := "ply\nformat binary_little_endian 1.0\n" +
		"element vertex " + fmt.Sprintf("%d", uint64(math.MaxUint64)) + "\n" +
		"property float x\nproperty float y\nproperty float z\nend_header\n"
	_, err := NewDecoder(strings.NewReader(text))
	if !errors.Is(err, ErrOverflow) {
		t.Fatalf("expected block overflow, got %v", err)
	}

	listOverflow := "ply\nformat binary_little_endian 1.0\n" +
		"element vertex " + fmt.Sprintf("%d", uint64(math.MaxUint64)/4+1) +
		"\nproperty float x\nproperty float y\nproperty float z\nend_header\n"
	var body bytes.Buffer
	body.WriteString(listOverflow)
	_, err = collectTokens(&body)
	if !errors.Is(err, ErrOverflow) {
		t.Fatalf("expected list payload overflow, got %v", err)
	}
}

func TestNegativeListCountRejected(t *testing.T) {
	var body bytes.Buffer
	body.WriteString("ply\nformat binary_little_endian 1.0\n")
	body.WriteString("element face 1\nproperty list char int indices\nend_header\n")
	body.WriteByte(0xFF)
	_, err := collectTokens(&body)
	if !errors.Is(err, ErrMalformed) {
		t.Fatalf("expected malformed negative count, got %v", err)
	}
}

func TestEndiannessRespected(t *testing.T) {
	data := encodeSample(t, sampleHeader(FormatBinaryBigEndian))
	marker := []byte("end_header\n")
	headerEnd := bytes.Index(data, marker) + len(marker)
	if data[headerEnd] != byte(uint64(math.Float32bits(-1.5))>>24) {
		t.Fatal("first body byte does not match big-endian encoding")
	}

	leHeader := bytes.Replace(data[:headerEnd], []byte("binary_big_endian"),
		[]byte("binary_little_endian"), 1)
	swapped := append(append([]byte{}, leHeader...), data[headerEnd:]...)
	tokens, err := collectTokens(bytes.NewReader(swapped))
	if err != nil {
		t.Fatalf("decode with swapped marker: %v", err)
	}
	if got := tokens[1].asFloat32(); got == -1.5 {
		t.Fatalf("swapped endian marker unexpectedly produced the original value")
	}
}

func TestTrailingBytesRejected(t *testing.T) {
	data := encodeSample(t, sampleHeader(FormatBinaryLittleEndian))
	trailing := append(append([]byte{}, data...), 0xAA)
	_, err := collectTokens(bytes.NewReader(trailing))
	if !errors.Is(err, ErrMalformed) {
		t.Fatalf("expected malformed trailing data, got %v", err)
	}
}

func TestTruncatedListCountField(t *testing.T) {
	data := encodeSample(t, sampleHeader(FormatBinaryLittleEndian))
	marker := []byte("end_header\n")
	headerEnd := bytes.Index(data, marker) + len(marker)
	vertexBlock := 4 * 13
	faceOffset := headerEnd + vertexBlock

	for cut := faceOffset; cut < faceOffset+1; cut++ {
		_, err := collectTokens(bytes.NewReader(data[:cut]))
		if !errors.Is(err, ErrTruncated) {
			t.Fatalf("expected truncated list count at cut %d, got %v", cut, err)
		}
	}

	halfList := faceOffset + 1 + 1
	_, err := collectTokens(bytes.NewReader(data[:halfList]))
	if !errors.Is(err, ErrTruncated) {
		t.Fatalf("expected truncated list payload, got %v", err)
	}
}

func TestConcurrentDecodersIndependent(t *testing.T) {
	data := encodeSample(t, sampleHeader(FormatBinaryLittleEndian))
	const goroutines = 32
	var wg sync.WaitGroup
	errs := make(chan error, goroutines)
	for worker := 0; worker < goroutines; worker++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(seed))
			sizes := []int{1 + rng.Intn(11), 1 + rng.Intn(5)}
			tokens, err := collectTokens(&fragmentReader{data: data, sizes: sizes})
			if err != nil {
				errs <- err
				return
			}
			if len(tokens) != 31 {
				errs <- fmt.Errorf("worker %d got %d tokens", seed, len(tokens))
			}
		}(int64(worker + 1))
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Fatal(err)
	}
}

func TestBufferBudget(t *testing.T) {
	const budget = 256 * 1024
	if ioBufferSize+maxHeaderBytes > budget {
		t.Fatalf("resident buffers %d exceed budget %d",
			ioBufferSize+maxHeaderBytes, budget)
	}

	dec, err := NewDecoder(bytes.NewReader(encodeSample(t, sampleHeader(FormatBinaryLittleEndian))))
	if err != nil {
		t.Fatal(err)
	}
	if cap(dec.r.buf) > ioBufferSize {
		t.Fatalf("decoder buffer grew beyond %d bytes", ioBufferSize)
	}

	var out bytes.Buffer
	enc, err := NewEncoder(&out, sampleHeader(FormatBinaryLittleEndian))
	if err != nil {
		t.Fatal(err)
	}
	if enc.w.Size() > ioBufferSize {
		t.Fatalf("encoder buffer grew beyond %d bytes", ioBufferSize)
	}
}

func TestEncoderClosureAndRangeChecks(t *testing.T) {
	header := sampleHeader(FormatBinaryLittleEndian)
	var out bytes.Buffer
	enc, err := NewEncoder(&out, header)
	if err != nil {
		t.Fatal(err)
	}

	if err := enc.WriteScalar(1); !errors.Is(err, ErrMalformed) {
		t.Fatalf("expected BeginElement enforcement, got %v", err)
	}

	var out2 bytes.Buffer
	enc2, err := NewEncoder(&out2, header)
	if err != nil {
		t.Fatal(err)
	}
	if err := enc2.BeginElement(0); err != nil {
		t.Fatal(err)
	}
	if err := enc2.WriteScalar(math.MaxUint64); !errors.Is(err, ErrOverflow) {
		t.Fatalf("expected 32-bit value overflow, got %v", err)
	}
	if err := enc2.Close(); !errors.Is(err, ErrOverflow) {
		t.Fatalf("expected sticky overflow on close, got %v", err)
	}

	var out3 bytes.Buffer
	enc3, err := NewEncoder(&out3, header)
	if err != nil {
		t.Fatal(err)
	}
	if err := enc3.Close(); !errors.Is(err, ErrMalformed) {
		t.Fatalf("expected incomplete close rejection, got %v", err)
	}
	if err := enc3.Close(); !errors.Is(err, ErrClosed) {
		t.Fatalf("expected closed encoder, got %v", err)
	}
}

func TestEmptyElementsAccepted(t *testing.T) {
	header := &Header{
		Format: FormatBinaryLittleEndian,
		Elements: []Element{
			{Name: "vertex", Count: 0, Properties: []Property{{Name: "x", Type: TypeFloat}}},
			{Name: "face", Count: 0, Properties: []Property{{Name: "i", IsList: true, CountType: TypeUChar, Type: TypeInt}}},
		},
	}
	var out bytes.Buffer
	enc, err := NewEncoder(&out, header)
	if err != nil {
		t.Fatal(err)
	}
	if err := enc.Close(); err != nil {
		t.Fatalf("close empty layout: %v", err)
	}
	tokens, err := collectTokens(bytes.NewReader(out.Bytes()))
	if err != nil {
		t.Fatalf("decode empty layout: %v", err)
	}
	if len(tokens) != 4 {
		t.Fatalf("expected start/end pair per element, got %d tokens", len(tokens))
	}
	if _, err := collectTokens(strings.NewReader("ply\nformat binary_little_endian 1.0\nend_header\n")); err != nil {
		t.Fatalf("zero elements should be legal: %v", err)
	}
}

func TestFuzzNoPanic(t *testing.T) {
	if testing.Short() {
		t.Skip("fuzz-like sweep skipped in short mode")
	}
	base := encodeSample(t, sampleHeader(FormatBinaryLittleEndian))
	rng := rand.New(rand.NewSource(99))
	for trial := 0; trial < 400; trial++ {
		mutated := append([]byte{}, base...)
		mutations := 1 + rng.Intn(8)
		for index := 0; index < mutations; index++ {
			pos := rng.Intn(len(mutated))
			switch rng.Intn(3) {
			case 0:
				mutated[pos] = byte(rng.Intn(256))
			case 1:
				mutated = append(mutated[:pos], mutated[pos+1:]...)
			default:
				mutated = append(mutated, byte(rng.Intn(256)))
			}
			if len(mutated) == 0 {
				break
			}
		}
		func() {
			defer func() {
				if recovered := recover(); recovered != nil {
					t.Fatalf("trial %d panicked: %v", trial, recovered)
				}
			}()
			_, _ = collectTokens(bytes.NewReader(mutated))
		}()
	}
}
