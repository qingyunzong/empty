package nfs4

import (
	"fmt"

	"prescreen.local/ps-ffec415cd7/xdr"
)

// CompoundRequest is COMPOUND4args.
type CompoundRequest struct {
	Tag          string
	MinorVersion uint32
	Ops          []RequestOperation
}

// Encode encodes the complete COMPOUND request XDR message.
func (r *CompoundRequest) Encode() ([]byte, error) {
	writer := xdr.NewWriterSize(256)
	if err := r.EncodeXDR(writer); err != nil {
		return nil, err
	}
	return writer.Bytes(), nil
}

// EncodeXDR writes COMPOUND4args into w.
func (r *CompoundRequest) EncodeXDR(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil compound request")
	}
	if len(r.Tag) > MaxTagSize {
		return fmt.Errorf("compound tag length %d exceeds %d: %w", len(r.Tag), MaxTagSize, ErrInvalidTag)
	}
	if len(r.Ops) > MaxCompoundOps {
		return fmt.Errorf("compound operation count %d exceeds %d: %w", len(r.Ops), MaxCompoundOps, ErrTooManyOps)
	}
	if err := w.WriteString(r.Tag); err != nil {
		return fmt.Errorf("encode compound tag: %w", err)
	}
	w.WriteUint32(r.MinorVersion)
	if err := w.WriteLength(len(r.Ops)); err != nil {
		return fmt.Errorf("encode compound operation count: %w", err)
	}
	for index, op := range r.Ops {
		if op == nil {
			return fmt.Errorf("compound operation %d is nil", index)
		}
		w.WriteUint32(uint32(op.OpCode()))
		if err := op.EncodeArgs(w); err != nil {
			return fmt.Errorf("encode compound operation %d (opcode %d): %w", index, op.OpCode(), err)
		}
	}
	return nil
}

// DecodeCompoundRequest decodes a complete COMPOUND4args packet using the
// default operation limit.
func DecodeCompoundRequest(data []byte) (*CompoundRequest, error) {
	return DecodeCompoundRequestWithLimit(data, MaxCompoundOps)
}

// DecodeCompoundRequestWithLimit decodes COMPOUND4args and rejects more than
// maxOps operations. A non-positive maxOps selects the default safe limit.
func DecodeCompoundRequestWithLimit(data []byte, maxOps int) (*CompoundRequest, error) {
	if maxOps <= 0 {
		maxOps = MaxCompoundOps
	}
	reader := xdr.NewReader(data)
	request, err := DecodeCompoundRequestReader(reader, maxOps)
	if err != nil {
		return nil, err
	}
	if reader.Remaining() != 0 {
		return nil, fmt.Errorf("%d trailing bytes after COMPOUND request: %w", reader.Remaining(), ErrTrailingBytes)
	}
	return request, nil
}

// DecodeCompoundRequestReader decodes COMPOUND4args from an existing reader.
// It does not require the reader to be at the end, allowing RPC or framing
// layers to consume a prefix when appropriate.
func DecodeCompoundRequestReader(reader *xdr.Reader, maxOps int) (*CompoundRequest, error) {
	if reader == nil {
		return nil, fmt.Errorf("nil XDR reader")
	}
	if maxOps <= 0 {
		maxOps = MaxCompoundOps
	}
	tag, err := reader.ReadUTF8String()
	if err != nil {
		return nil, fmt.Errorf("decode COMPOUND tag: %w", err)
	}
	if len(tag) > MaxTagSize {
		return nil, fmt.Errorf("compound tag length %d exceeds %d: %w", len(tag), MaxTagSize, ErrInvalidTag)
	}
	minorVersion, err := reader.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode COMPOUND minor version: %w", err)
	}
	countValue, err := reader.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode COMPOUND operation count: %w", err)
	}
	count64 := uint64(countValue)
	if count64 > uint64(maxOps) {
		return nil, fmt.Errorf("COMPOUND operation count %d exceeds limit %d: %w", count64, maxOps, ErrTooManyOps)
	}
	// Every operation union contains at least its four-byte discriminator.
	// This O(1) check rejects absurd counts before allocating the result slice.
	if count64 > uint64(reader.Remaining())/4 {
		return nil, fmt.Errorf("COMPOUND operation count %d needs at least %d bytes but %d remain: %w",
			count64, count64*4, reader.Remaining(), xdr.ErrTruncated)
	}
	count := int(count64)
	request := &CompoundRequest{
		Tag:          tag,
		MinorVersion: minorVersion,
		Ops:          make([]RequestOperation, 0, count),
	}
	for index := 0; index < count; index++ {
		codeValue, err := reader.ReadUint32()
		if err != nil {
			return nil, fmt.Errorf("decode operation opcode at index %d: %w", index, err)
		}
		op, err := decodeRequestOp(reader, OpCode(codeValue))
		if err != nil {
			return nil, fmt.Errorf("decode COMPOUND operation %d (opcode %d): %w", index, codeValue, err)
		}
		request.Ops = append(request.Ops, op)
	}
	return request, nil
}

func decodeRequestOp(reader *xdr.Reader, code OpCode) (RequestOperation, error) {
	switch code {
	case OpPutFH:
		handle, err := DecodeFileHandle(reader)
		if err != nil {
			return nil, err
		}
		return NewPutFHRequest(handle), nil
	case OpRestoreFH:
		handle, err := DecodeFileHandle(reader)
		if err != nil {
			return nil, err
		}
		return NewRestoreFHRequest(handle), nil
	case OpPutRootFH, OpPutPubFH, OpGetFH, OpSaveFH, OpLookupRoot:
		return &EmptyRequest{Op: code}, nil
	case OpGetAttr:
		return DecodeGetAttrArgs(reader)
	case OpLookup:
		return DecodeLookupArgs(reader)
	case OpRead:
		return DecodeReadArgs(reader)
	case OpWrite:
		return DecodeWriteArgs(reader)
	case OpClose:
		return DecodeCloseArgs(reader)
	case OpCommit:
		return DecodeCommitArgs(reader)
	case OpLayoutGet:
		return DecodeLayoutGetArgs(reader)
	default:
		return nil, fmt.Errorf("opcode %d is not supported by this codec: %w", code, ErrInvalidOp)
	}
}

// CompoundResponse is COMPOUND4res.
type CompoundResponse struct {
	Status  Status
	Tag     string
	Results []ResultOperation
}

// Encode encodes the complete COMPOUND response XDR message.
func (r *CompoundResponse) Encode() ([]byte, error) {
	writer := xdr.NewWriterSize(256)
	if err := r.EncodeXDR(writer); err != nil {
		return nil, err
	}
	return writer.Bytes(), nil
}

// EncodeXDR writes COMPOUND4res into w.
func (r *CompoundResponse) EncodeXDR(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil compound response")
	}
	if len(r.Tag) > MaxTagSize {
		return fmt.Errorf("compound tag length %d exceeds %d: %w", len(r.Tag), MaxTagSize, ErrInvalidTag)
	}
	if len(r.Results) > MaxCompoundOps {
		return fmt.Errorf("compound result count %d exceeds %d: %w", len(r.Results), MaxCompoundOps, ErrTooManyOps)
	}
	w.WriteUint32(uint32(r.Status))
	if err := w.WriteString(r.Tag); err != nil {
		return fmt.Errorf("encode response tag: %w", err)
	}
	if err := w.WriteLength(len(r.Results)); err != nil {
		return fmt.Errorf("encode result count: %w", err)
	}
	for index, result := range r.Results {
		if result == nil {
			return fmt.Errorf("compound result %d is nil", index)
		}
		w.WriteUint32(uint32(result.OpCode()))
		if err := result.EncodeResult(w); err != nil {
			return fmt.Errorf("encode COMPOUND result %d (opcode %d): %w", index, result.OpCode(), err)
		}
	}
	return nil
}

// DecodeCompoundResponse decodes a complete COMPOUND4res packet.
func DecodeCompoundResponse(data []byte) (*CompoundResponse, error) {
	return DecodeCompoundResponseWithLimit(data, MaxCompoundOps)
}

// DecodeCompoundResponseWithLimit decodes COMPOUND4res with an operation cap.
func DecodeCompoundResponseWithLimit(data []byte, maxOps int) (*CompoundResponse, error) {
	if maxOps <= 0 {
		maxOps = MaxCompoundOps
	}
	reader := xdr.NewReader(data)
	response, err := DecodeCompoundResponseReader(reader, maxOps)
	if err != nil {
		return nil, err
	}
	if reader.Remaining() != 0 {
		return nil, fmt.Errorf("%d trailing bytes after COMPOUND response: %w", reader.Remaining(), ErrTrailingBytes)
	}
	return response, nil
}

// DecodeCompoundResponseReader decodes COMPOUND4res from an existing reader.
func DecodeCompoundResponseReader(reader *xdr.Reader, maxOps int) (*CompoundResponse, error) {
	if reader == nil {
		return nil, fmt.Errorf("nil XDR reader")
	}
	if maxOps <= 0 {
		maxOps = MaxCompoundOps
	}
	statusValue, err := reader.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode COMPOUND response status: %w", err)
	}
	tag, err := reader.ReadUTF8String()
	if err != nil {
		return nil, fmt.Errorf("decode COMPOUND response tag: %w", err)
	}
	if len(tag) > MaxTagSize {
		return nil, fmt.Errorf("compound tag length %d exceeds %d: %w", len(tag), MaxTagSize, ErrInvalidTag)
	}
	countValue, err := reader.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode COMPOUND result count: %w", err)
	}
	count64 := uint64(countValue)
	if count64 > uint64(maxOps) {
		return nil, fmt.Errorf("COMPOUND result count %d exceeds limit %d: %w", count64, maxOps, ErrTooManyOps)
	}
	if count64 > uint64(reader.Remaining())/4 {
		return nil, fmt.Errorf("COMPOUND result count %d needs at least %d bytes but %d remain: %w",
			count64, count64*4, reader.Remaining(), xdr.ErrTruncated)
	}
	count := int(count64)
	response := &CompoundResponse{
		Status:  Status(statusValue),
		Tag:     tag,
		Results: make([]ResultOperation, 0, count),
	}
	for index := 0; index < count; index++ {
		codeValue, err := reader.ReadUint32()
		if err != nil {
			return nil, fmt.Errorf("decode result opcode at index %d: %w", index, err)
		}
		result, err := decodeResultOp(reader, OpCode(codeValue))
		if err != nil {
			return nil, fmt.Errorf("decode COMPOUND result %d (opcode %d): %w", index, codeValue, err)
		}
		response.Results = append(response.Results, result)
	}
	return response, nil
}

func decodeResultOp(reader *xdr.Reader, code OpCode) (ResultOperation, error) {
	statusValue, err := reader.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode result status: %w", err)
	}
	status := Status(statusValue)

	switch code {
	case OpPutFH, OpPutRootFH, OpPutPubFH, OpSaveFH, OpRestoreFH,
		OpDelete, OpRemove, OpRename:
		return &StatusResult{Op: code, Status: status}, nil
	case OpGetFH, OpLookup:
		result := &FileHandleResult{Op: code, Status: status}
		if status == StatusOK {
			handle, err := DecodeFileHandle(reader)
			if err != nil {
				return nil, err
			}
			result.Handle = handle
		}
		return result, nil
	case OpGetAttr:
		result := &GetAttrResult{Status: status}
		if status == StatusOK {
			attributes, err := DecodeFattr(reader)
			if err != nil {
				return nil, err
			}
			result.Attributes = attributes
		}
		return result, nil
	case OpRead:
		result := &ReadResult{Status: status}
		if status == StatusOK {
			eof, err := reader.ReadBool()
			if err != nil {
				return nil, fmt.Errorf("decode READ eof: %w", err)
			}
			result.EOF = eof
			result.Data, err = reader.ReadOpaque()
			if err != nil {
				return nil, fmt.Errorf("decode READ data: %w", err)
			}
		}
		return result, nil
	case OpWrite:
		result := &WriteResult{Status: status}
		if status == StatusOK {
			if result.Count, err = reader.ReadUint32(); err != nil {
				return nil, fmt.Errorf("decode WRITE count: %w", err)
			}
			committed, err := reader.ReadUint32()
			if err != nil {
				return nil, fmt.Errorf("decode WRITE committed: %w", err)
			}
			result.Committed = StableHow(committed)
			if !result.Committed.Valid() {
				return nil, fmt.Errorf("WRITE committed stable_how %d: %w", committed, ErrInvalidStableHow)
			}
		}
		return result, nil
	case OpClose:
		result := &CloseResult{Status: status}
		if status == StatusOK {
			stateID, err := DecodeStateID(reader)
			if err != nil {
				return nil, err
			}
			result.StateID = stateID
		}
		return result, nil
	case OpCommit:
		result := &CommitResult{Status: status}
		if status == StatusOK {
			committed, err := reader.ReadUint32()
			if err != nil {
				return nil, fmt.Errorf("decode COMMIT committed: %w", err)
			}
			result.Committed = StableHow(committed)
			if !result.Committed.Valid() {
				return nil, fmt.Errorf("COMMIT committed stable_how %d: %w", committed, ErrInvalidStableHow)
			}
		}
		return result, nil
	case OpLayoutGet:
		result := &LayoutGetResult{Status: status}
		switch status {
		case StatusOK:
			ok, err := DecodeLayoutGetOK(reader)
			if err != nil {
				return nil, err
			}
			result.OK = ok
		case StatusLayoutTryLater:
			tryLater, err := DecodeLayoutTryLater(reader)
			if err != nil {
				return nil, err
			}
			result.TryLater = tryLater
		}
		return result, nil
	default:
		return nil, fmt.Errorf("result opcode %d is not supported by this codec: %w", code, ErrInvalidOp)
	}
}
