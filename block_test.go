package coaptcp

import (
	"bytes"
	"errors"
	"testing"
)

func TestBERTBlockSizeValidation(t *testing.T) {
	valid := []int{1024, 2048}
	for _, size := range valid {
		if err := ValidateBERTBlockSize(size); err != nil {
			t.Fatalf("size %d rejected: %v", size, err)
		}
	}

	invalid := []int{0, 512, 1536, 4096, 2047, 1023, 1 << 20}
	for _, size := range invalid {
		if err := ValidateBERTBlockSize(size); !errors.Is(err, ErrInvalidBERT) {
			t.Fatalf("size %d got %v, want ErrInvalidBERT", size, err)
		}
	}
}

func TestBERTParsingAndEncoding(t *testing.T) {
	// Generic RFC 7959 3-byte layout: NUM in the high 20 bits (BERT caps it
	// to 16 bits), M in bit 3 and SZX in the low 3 bits. NUM=4, M=1, SZX=7
	// therefore encodes as raw = 4<<4 | 1<<3 | 7 = 0x4F -> [00 00 4F].
	block, err := ParseBlock([]byte{0x00, 0x00, 0x4F})
	if err != nil {
		t.Fatalf("ParseBlock: %v", err)
	}
	if !block.IsBERT() || block.Number != 4 || !block.More || block.SZX != 7 {
		t.Fatalf("unexpected block: %+v", block)
	}

	encoded, err := EncodeBlock(block)
	if err != nil {
		t.Fatalf("EncodeBlock: %v", err)
	}
	if !bytes.Equal(encoded, []byte{0x00, 0x00, 0x4F}) {
		t.Fatalf("encoded=%x", encoded)
	}

	// BERT must use the 3-byte form; a short value is illegal.
	if _, err := ParseBlock([]byte{0x0F}); !errors.Is(err, ErrInvalidBERT) {
		t.Fatalf("short BERT got %v", err)
	}
	if _, err := ParseBlock([]byte{}); !errors.Is(err, ErrInvalidBlock) {
		t.Fatalf("empty value got %v", err)
	}
	if _, err := ParseBlock([]byte{1, 2, 3, 4}); !errors.Is(err, ErrInvalidBlock) {
		t.Fatalf("4-byte value got %v", err)
	}
}

func TestBERTNumAlignment(t *testing.T) {
	// Block size 2048 => stride 2: NUM must be even.
	if err := ValidateBERTBlock(Block{Number: 6, More: true, SZX: 7}, 2048); err != nil {
		t.Fatalf("aligned NUM rejected: %v", err)
	}
	if err := ValidateBERTBlock(Block{Number: 5, More: true, SZX: 7}, 2048); !errors.Is(err, ErrInvalidBERT) {
		t.Fatalf("misaligned NUM got %v", err)
	}
	// Block size 1024 => stride 1: any 16-bit NUM is aligned.
	if err := ValidateBERTBlock(Block{Number: 65535, SZX: 7}, 1024); err != nil {
		t.Fatalf("stride-1 NUM rejected: %v", err)
	}
	if err := ValidateBERTBlock(Block{Number: 65536, SZX: 7}, 1024); !errors.Is(err, ErrInvalidBERT) {
		t.Fatalf("17-bit NUM got %v", err)
	}
	// Non-BERT block must be rejected by the BERT validator.
	if err := ValidateBERTBlock(Block{Number: 0, SZX: 6}, 1024); !errors.Is(err, ErrInvalidBERT) {
		t.Fatalf("SZX 6 got %v", err)
	}
}

func TestBERTTransferPayloadAlignment(t *testing.T) {
	full := make([]byte, 2048)
	twoChunks := make([]byte, 4096)
	short := make([]byte, 100)

	if err := ValidateBERTTransfer(Block{Number: 0, More: true, SZX: 7}, 2048, full); err != nil {
		t.Fatalf("single chunk: %v", err)
	}
	if err := ValidateBERTTransfer(Block{Number: 2, More: true, SZX: 7}, 2048, twoChunks); err != nil {
		t.Fatalf("two chunks: %v", err)
	}
	if err := ValidateBERTTransfer(Block{Number: 4, SZX: 7}, 2048, short); err != nil {
		t.Fatalf("final short chunk: %v", err)
	}

	// More=1 with an empty or non-multiple payload is illegal.
	if err := ValidateBERTTransfer(Block{Number: 0, More: true, SZX: 7}, 2048, nil); !errors.Is(err, ErrInvalidBERT) {
		t.Fatalf("empty More payload got %v", err)
	}
	if err := ValidateBERTTransfer(Block{Number: 0, More: true, SZX: 7}, 2048, short); !errors.Is(err, ErrInvalidBERT) {
		t.Fatalf("partial More payload got %v", err)
	}
	// Final block cannot exceed the negotiated block size.
	if err := ValidateBERTTransfer(Block{Number: 4, SZX: 7}, 1024, full); !errors.Is(err, ErrInvalidBERT) {
		t.Fatalf("oversized final payload got %v", err)
	}
}

func TestOrdinaryBlockRoundTrip(t *testing.T) {
	blocks := []Block{
		{Number: 0, More: true, SZX: 6},
		{Number: 12, SZX: 0},
		{Number: 4096, More: true, SZX: 3},
	}
	for _, block := range blocks {
		encoded, err := EncodeBlock(block)
		if err != nil {
			t.Fatalf("EncodeBlock %+v: %v", block, err)
		}
		decoded, err := ParseBlock(encoded)
		if err != nil {
			t.Fatalf("ParseBlock %x: %v", encoded, err)
		}
		if decoded != block {
			t.Fatalf("round trip %+v -> %x -> %+v", block, encoded, decoded)
		}
		if err := ValidateBlock(decoded); err != nil {
			t.Fatalf("ValidateBlock: %v", err)
		}
	}

	if err := ValidateBlock(Block{SZX: 7}); !errors.Is(err, ErrInvalidBlock) {
		t.Fatalf("SZX 7 in ordinary validator got %v", err)
	}
}

func TestValidateMessageBlocksIntegration(t *testing.T) {
	bertValue, err := EncodeBlock(Block{Number: 8, More: true, SZX: 7})
	if err != nil {
		t.Fatalf("EncodeBlock: %v", err)
	}
	msg := &Message{
		Code:    CodePOST,
		Options: Options{{Number: Block1Number, Value: bertValue}, {Number: Block2Number, Value: []byte{0x87}}},
	}
	// Short BERT form inside a real message must be reported.
	if err := ValidateMessageBlocks(msg); !errors.Is(err, ErrInvalidBERT) {
		t.Fatalf("got %v, want ErrInvalidBERT", err)
	}

	msg.Options[1].Value = []byte{0x1B} // ordinary block NUM=1 M=1 SZX=3
	if err := ValidateMessageBlocks(msg); err != nil {
		t.Fatalf("valid message blocks: %v", err)
	}
}
