package nfs4

import (
	"encoding/binary"
	"fmt"
	"math"

	"prescreen.local/ps-ffec415cd7/xdr"
)

const (
	RPCMessageCall  uint32 = 0
	RPCMessageReply uint32 = 1

	RPCReplyAccepted uint32 = 0
	RPCReplyDenied   uint32 = 1

	RPCAcceptSuccess      uint32 = 0
	RPCAcceptProgUnavail  uint32 = 1
	RPCAcceptProgMismatch uint32 = 2
	RPCAcceptProcUnavail  uint32 = 3
	RPCAcceptGarbageArgs  uint32 = 4
	RPCAcceptSystemErr    uint32 = 5

	RPCAuthNull uint32 = 0

	RPCRecordLastFlag  uint32 = 0x80000000
	RPCRecordMaxLength        = math.MaxInt32
)

// RPCAuth is an RPC opaque_auth value: flavor followed by counted body.
type RPCAuth struct {
	Flavor uint32
	Body   []byte
}

// RPCCall is the subset of an RPCv2 CALL message needed by the gateway.
type RPCCall struct {
	XID        uint32
	RPCVersion uint32
	Program    uint32
	Version    uint32
	Procedure  uint32
	Credential RPCAuth
	Verifier   RPCAuth
	Payload    []byte
}

// RPCReply is an accepted RPCv2 REPLY message with its NFS payload.
type RPCReply struct {
	XID        uint32
	Stat       uint32
	Verifier   RPCAuth
	AcceptStat uint32
	Payload    []byte
}

func decodeRPCAuth(reader *xdr.Reader, name string) (RPCAuth, error) {
	flavor, err := reader.ReadUint32()
	if err != nil {
		return RPCAuth{}, fmt.Errorf("decode RPC %s flavor: %w", name, err)
	}
	body, err := reader.ReadOpaque()
	if err != nil {
		return RPCAuth{}, fmt.Errorf("decode RPC %s body: %w", name, err)
	}
	return RPCAuth{Flavor: flavor, Body: body}, nil
}

func encodeRPCAuth(writer *xdr.Writer, auth RPCAuth) error {
	writer.WriteUint32(auth.Flavor)
	return writer.WriteOpaque(auth.Body)
}

// DecodeRPCCall parses an RPCv2 CALL envelope. The Payload slice aliases data.
func DecodeRPCCall(data []byte) (*RPCCall, error) {
	reader := xdr.NewReader(data)
	call := &RPCCall{}
	var err error
	if call.XID, err = reader.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode RPC xid: %w", err)
	}
	messageType, err := reader.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode RPC message type: %w", err)
	}
	if messageType != RPCMessageCall {
		return nil, fmt.Errorf("RPC message type %d is not CALL: %w", messageType, ErrInvalidRPC)
	}
	if call.RPCVersion, err = reader.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode RPC version: %w", err)
	}
	if call.RPCVersion != RPCVersion2 {
		return nil, fmt.Errorf("unsupported RPC version %d: %w", call.RPCVersion, ErrInvalidRPC)
	}
	if call.Program, err = reader.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode RPC program: %w", err)
	}
	if call.Version, err = reader.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode RPC program version: %w", err)
	}
	if call.Procedure, err = reader.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode RPC procedure: %w", err)
	}
	if call.Credential, err = decodeRPCAuth(reader, "credential"); err != nil {
		return nil, err
	}
	if call.Verifier, err = decodeRPCAuth(reader, "verifier"); err != nil {
		return nil, err
	}
	call.Payload = reader.RemainingBytes()
	return call, nil
}

// EncodeRPCCall encodes an RPCv2 CALL with the supplied payload.
func EncodeRPCCall(xid, program, version, procedure uint32, credential, verifier RPCAuth, payload []byte) ([]byte, error) {
	if len(payload) > math.MaxUint32 {
		return nil, fmt.Errorf("RPC payload length %d: %w", len(payload), xdr.ErrLength)
	}
	writer := xdr.NewWriterSize(40 + len(payload))
	writer.WriteUint32(xid)
	writer.WriteUint32(RPCMessageCall)
	writer.WriteUint32(RPCVersion2)
	writer.WriteUint32(program)
	writer.WriteUint32(version)
	writer.WriteUint32(procedure)
	if err := encodeRPCAuth(writer, credential); err != nil {
		return nil, err
	}
	if err := encodeRPCAuth(writer, verifier); err != nil {
		return nil, err
	}
	writer.AppendRaw(payload)
	return writer.Bytes(), nil
}

// EncodeRPCCompoundRequest wraps a COMPOUND request in an AUTH_NULL RPC CALL
// for NFS program 100003, version 4, procedure COMPOUND (1).
func EncodeRPCCompoundRequest(request *CompoundRequest, xid uint32) ([]byte, error) {
	payload, err := request.Encode()
	if err != nil {
		return nil, err
	}
	nullAuth := RPCAuth{Flavor: RPCAuthNull}
	return EncodeRPCCall(xid, NFSProgram, NFSVersion4, NFSProcCompound, nullAuth, nullAuth, payload)
}

// DecodeRPCCompoundRequest validates the RPC CALL and decodes its COMPOUND
// payload.
func DecodeRPCCompoundRequest(data []byte) (*CompoundRequest, error) {
	call, err := DecodeRPCCall(data)
	if err != nil {
		return nil, err
	}
	if call.Program != NFSProgram || call.Version != NFSVersion4 || call.Procedure != NFSProcCompound {
		return nil, fmt.Errorf("RPC call is %d/%d/%d, want NFSv4 COMPOUND %d/%d/%d: %w",
			call.Program, call.Version, call.Procedure, NFSProgram, NFSVersion4, NFSProcCompound, ErrInvalidRPC)
	}
	return DecodeCompoundRequest(call.Payload)
}

// DecodeRPCReply parses an accepted RPCv2 REPLY envelope.
func DecodeRPCReply(data []byte) (*RPCReply, error) {
	reader := xdr.NewReader(data)
	reply := &RPCReply{}
	var err error
	if reply.XID, err = reader.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode RPC reply xid: %w", err)
	}
	messageType, err := reader.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode RPC reply type: %w", err)
	}
	if messageType != RPCMessageReply {
		return nil, fmt.Errorf("RPC message type %d is not REPLY: %w", messageType, ErrInvalidRPC)
	}
	reply.Stat, err = reader.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode RPC reply stat: %w", err)
	}
	if reply.Stat == RPCReplyDenied {
		rejectStat, readErr := reader.ReadUint32()
		if readErr != nil {
			return nil, fmt.Errorf("decode RPC rejection stat: %w", readErr)
		}
		return nil, fmt.Errorf("RPC reply denied with rejection %d: %w", rejectStat, ErrUnsupportedRPCReply)
	}
	if reply.Stat != RPCReplyAccepted {
		return nil, fmt.Errorf("unknown RPC reply stat %d: %w", reply.Stat, ErrInvalidRPC)
	}
	if reply.Verifier, err = decodeRPCAuth(reader, "reply verifier"); err != nil {
		return nil, err
	}
	if reply.AcceptStat, err = reader.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode RPC accept stat: %w", err)
	}
	if reply.AcceptStat != RPCAcceptSuccess {
		return nil, fmt.Errorf("RPC accept status %d: %w", reply.AcceptStat, ErrUnsupportedRPCReply)
	}
	reply.Payload = reader.RemainingBytes()
	return reply, nil
}

// EncodeRPCCompoundResponse wraps a COMPOUND response in an accepted AUTH_NULL
// RPC REPLY.
func EncodeRPCCompoundResponse(response *CompoundResponse, xid uint32) ([]byte, error) {
	payload, err := response.Encode()
	if err != nil {
		return nil, err
	}
	writer := xdr.NewWriterSize(48 + len(payload))
	writer.WriteUint32(xid)
	writer.WriteUint32(RPCMessageReply)
	writer.WriteUint32(RPCReplyAccepted)
	writer.WriteUint32(RPCAuthNull)
	writer.WriteUint32(0)
	writer.WriteUint32(RPCAcceptSuccess)
	writer.AppendRaw(payload)
	return writer.Bytes(), nil
}

// DecodeRPCCompoundResponse validates an accepted RPC REPLY and decodes its
// COMPOUND response payload.
func DecodeRPCCompoundResponse(data []byte) (*CompoundResponse, error) {
	reply, err := DecodeRPCReply(data)
	if err != nil {
		return nil, err
	}
	return DecodeCompoundResponse(reply.Payload)
}

// EncodeRPCRecord wraps one RPC message in a single TCP RPC record marker.
// The marker's low 31 bits are the message length and the high bit marks the
// last fragment.
func EncodeRPCRecord(message []byte) ([]byte, error) {
	if len(message) > RPCRecordMaxLength {
		return nil, fmt.Errorf("RPC record length %d exceeds %d: %w", len(message), RPCRecordMaxLength, xdr.ErrLength)
	}
	record := make([]byte, 0, 4+len(message))
	var marker [4]byte
	binary.BigEndian.PutUint32(marker[:], RPCRecordLastFlag|uint32(len(message)))
	record = append(record, marker[:]...)
	record = append(record, message...)
	return record, nil
}

// DecodeRPCRecordMarker reads and validates a TCP RPC record marker. It returns
// the last-fragment flag, payload length, and marker size.
func DecodeRPCRecordMarker(data []byte) (last bool, length int, markerSize int, err error) {
	if len(data) < 4 {
		return false, 0, 0, fmt.Errorf("RPC record marker truncated: %w", xdr.ErrTruncated)
	}
	marker := binary.BigEndian.Uint32(data[:4])
	length = int(marker &^ RPCRecordLastFlag)
	if length > RPCRecordMaxLength {
		return false, 0, 0, fmt.Errorf("RPC record length %d exceeds limit: %w", length, xdr.ErrLength)
	}
	return marker&RPCRecordLastFlag != 0, length, 4, nil
}
