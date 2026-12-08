package smb2

import (
	"encoding/binary"
	"errors"
	"testing"
)

func TestRejectTruncatedPayloadOffsets(t *testing.T) {
	negotiate := make([]byte, negotiateRequestFixed)
	binary.LittleEndian.PutUint16(negotiate[:2], 36)
	binary.LittleEndian.PutUint16(negotiate[28:], HeaderSize+negotiateRequestFixed)
	frame := buildHeader(t, CommandNegotiate, 0, negotiate)
	if _, err := DecodeFrame(frame); !errors.Is(err, ErrUnalignedContext) {
		t.Fatalf("negotiate: expected unaligned context, got %v", err)
	}

	create := make([]byte, createRequestFixed)
	binary.LittleEndian.PutUint16(create[:2], 57)
	binary.LittleEndian.PutUint32(create[52:], HeaderSize+createRequestFixed)
	binary.LittleEndian.PutUint32(create[56:], 32)
	frame = buildHeader(t, CommandCreate, 0, create)
	if _, err := DecodeFrame(frame); !errors.Is(err, ErrUnalignedContext) {
		t.Fatalf("create: expected unaligned context, got %v", err)
	}

	session := make([]byte, sessionRequestFixed)
	binary.LittleEndian.PutUint16(session[:2], 25)
	binary.LittleEndian.PutUint32(session[16:], HeaderSize+sessionRequestFixed)
	binary.LittleEndian.PutUint32(session[20:], 8)
	frame = buildHeader(t, CommandSessionSetup, 0, session)
	if _, err := DecodeFrame(frame); !errors.Is(err, ErrLengthOverflow) {
		t.Fatalf("session: expected length overflow, got %v", err)
	}
}

func TestRejectUnalignedContextOffsets(t *testing.T) {
	payload := make([]byte, negotiateRequestFixed+4+8)
	binary.LittleEndian.PutUint16(payload[:2], 36)
	binary.LittleEndian.PutUint32(payload[28:], HeaderSize+negotiateRequestFixed+5)
	frame := buildHeader(t, CommandNegotiate, 0, payload)
	if _, err := DecodeFrame(frame); !errors.Is(err, ErrUnalignedContext) {
		t.Fatalf("expected unaligned context, got %v", err)
	}

	payload = make([]byte, createRequestFixed+16)
	binary.LittleEndian.PutUint16(payload[:2], 57)
	binary.LittleEndian.PutUint32(payload[52:], HeaderSize+createRequestFixed+5)
	binary.LittleEndian.PutUint32(payload[56:], 4)
	frame = buildHeader(t, CommandCreate, 0, payload)
	if _, err := DecodeFrame(frame); !errors.Is(err, ErrUnalignedContext) {
		t.Fatalf("expected unaligned create context, got %v", err)
	}
}
