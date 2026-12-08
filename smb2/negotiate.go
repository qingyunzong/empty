package smb2

const (
	negotiateRequestFixed  = 36
	negotiateResponseFixed = 64
	negotiateContextFixed  = 8

	NegotiateContextPreauthIntegrity uint16 = 0x0001
	NegotiateContextEncryption       uint16 = 0x0002
	NegotiateContextSigning          uint16 = 0x0003
)

func decodeNegotiateRequest(payload []byte) (*NegotiateRequest, error) {
	if len(payload) < negotiateRequestFixed {
		return nil, ErrTruncated
	}
	dialectCount := int(read16(payload[2:]))
	if uint64(dialectCount) > uint64(maxInt)/2 {
		return nil, ErrLengthOverflow
	}
	if uint64(dialectCount) > (uint64(maxInt)-uint64(negotiateRequestFixed))/2 {
		return nil, ErrLengthOverflow
	}
	dialectBytes := dialectCount * 2
	if !fit(payload, negotiateRequestFixed, dialectBytes) {
		return nil, ErrLengthOverflow
	}

	contextOffset := int(read32(payload[28:]))
	contextRelative := 0
	if contextOffset != 0 {
		if uint64(contextOffset) > uint64(maxInt) {
			return nil, ErrOffsetOverflow
		}
		if contextOffset < HeaderSize+negotiateRequestFixed || !aligned(contextOffset) {
			return nil, ErrUnalignedContext
		}
		if contextOffset < HeaderSize {
			return nil, ErrOffsetOverflow
		}
		contextRelative = contextOffset - HeaderSize
		if contextRelative < negotiateRequestFixed+dialectBytes || contextRelative > len(payload) {
			return nil, ErrOffsetOverflow
		}
	}

	if contextOffset == 0 && negotiateRequestFixed+dialectBytes != len(payload) {
		return nil, ErrMalformed
	}

	request := &NegotiateRequest{
		DialectRevision: read16(payload[:2]),
		SecurityMode:    read16(payload[4:]),
		Capabilities:    read32(payload[8:]),
		ClientGUID:      payload[12:28],
		DialectData:     payload[negotiateRequestFixed : negotiateRequestFixed+dialectBytes],
	}

	if contextOffset != 0 {
		contexts, raw, err := decodeNegotiateContextList(payload[contextRelative:], -1)
		if err != nil {
			return nil, err
		}
		if len(raw) != len(payload)-contextRelative {
			return nil, ErrMalformed
		}
		request.Contexts = contexts
		request.NegotiateContextData = payload[contextRelative:]
	}

	return request, nil
}

func decodeNegotiateResponse(payload []byte) (*NegotiateResponse, error) {
	if len(payload) < negotiateResponseFixed {
		return nil, ErrTruncated
	}

	contextCount := int(read16(payload[6:]))
	securityOffset := int(read16(payload[56:]))
	securityLength := int(read16(payload[58:]))
	contextOffset := int(read32(payload[60:]))
	if uint64(contextOffset) > uint64(maxInt) {
		return nil, ErrOffsetOverflow
	}

	response := &NegotiateResponse{
		SecurityMode:          read16(payload[2:]),
		DialectRevision:       read16(payload[4:]),
		NegotiateContextCount: uint16(contextCount),
		ServerGUID:            payload[8:24],
		Capabilities:          read32(payload[24:]),
		MaxTransactSize:       read32(payload[28:]),
		MaxReadSize:           read32(payload[32:]),
		MaxWriteSize:          read32(payload[36:]),
		SystemTime:            read64(payload[40:]),
		ServerStartTime:       read64(payload[48:]),
	}

	contextRelative := len(payload)
	if contextCount > 0 {
		if contextOffset == 0 || !aligned(contextOffset) || contextOffset < HeaderSize+negotiateResponseFixed {
			return nil, ErrUnalignedContext
		}
		if contextOffset < HeaderSize {
			return nil, ErrOffsetOverflow
		}
		contextRelative = contextOffset - HeaderSize
		if contextRelative < negotiateResponseFixed || contextRelative > len(payload) {
			return nil, ErrOffsetOverflow
		}
	} else if contextOffset != 0 {
		return nil, ErrMalformed
	}

	if securityLength > 0 {
		if uint64(securityOffset) > uint64(maxInt) {
			return nil, ErrOffsetOverflow
		}
		if uint64(securityLength) > uint64(maxInt) {
			return nil, ErrLengthOverflow
		}
		if securityOffset < HeaderSize+negotiateResponseFixed || !fit(payload, securityOffset-HeaderSize, securityLength) {
			return nil, ErrLengthOverflow
		}
		securityRelative := securityOffset - HeaderSize
		if securityRelative+securityLength > contextRelative {
			return nil, ErrLengthOverflow
		}
		response.SecurityBlob = payload[securityRelative : securityRelative+securityLength]
	}

	if contextCount > 0 {
		contexts, raw, err := decodeNegotiateContextList(payload[contextRelative:], contextCount)
		if err != nil {
			return nil, err
		}
		remaining := payload[contextRelative+len(raw):]
		if len(remaining) != 0 && len(remaining) != negotiateContextFixed {
			return nil, ErrMalformed
		}
		if len(remaining) == negotiateContextFixed {
			for _, value := range remaining {
				if value != 0 {
					return nil, ErrMalformed
				}
			}
		}
		response.Contexts = contexts
		response.NegotiateContextData = payload[contextRelative:]
	}

	return response, nil
}

func decodeNegotiateContextList(region []byte, expected int) ([]NegotiateContext, []byte, error) {
	if len(region) == 0 {
		if expected == 0 {
			return nil, nil, nil
		}
		return nil, nil, ErrTruncated
	}

	capacity := expectedIfPositive(expected)
	if capacity == 0 {
		capacity = len(region) / (negotiateContextFixed + ContextAlignment)
	}
	contexts := make([]NegotiateContext, 0, capacity)
	pos := 0
	for expected < 0 || len(contexts) < expected {
		if !fit(region, pos, negotiateContextFixed) {
			return nil, nil, ErrTruncated
		}
		next := int(read32(region[pos:]))
		contextType := read16(region[pos+4:])
		dataLength := int(read16(region[pos+6:]))
		alignedLength, err := safeAlignUp(dataLength, ContextAlignment)
		if err != nil {
			return nil, nil, err
		}
		entryEnd := pos + negotiateContextFixed + alignedLength
		if entryEnd > len(region) {
			return nil, nil, ErrLengthOverflow
		}
		if err := validateNegotiateContext(contextType, region[pos+negotiateContextFixed:pos+negotiateContextFixed+dataLength]); err != nil {
			return nil, nil, err
		}
		contexts = append(contexts, NegotiateContext{
			Type: contextType,
			Data: region[pos+negotiateContextFixed : pos+negotiateContextFixed+dataLength],
		})

		if next == 0 {
			pos = entryEnd
			break
		}
		absoluteNext := pos + next
		if absoluteNext < entryEnd || absoluteNext > len(region) || !aligned(absoluteNext) {
			return nil, nil, ErrMalformed
		}
		pos = absoluteNext
	}

	if expected >= 0 && len(contexts) != expected {
		return nil, nil, ErrMalformed
	}
	return contexts, region[:pos], nil
}

func expectedIfPositive(expected int) int {
	if expected > 0 {
		return expected
	}
	return 0
}

func validateNegotiateContext(contextType uint16, data []byte) error {
	switch contextType {
	case NegotiateContextPreauthIntegrity:
		if len(data) < 4 {
			return ErrMalformed
		}
		hashCount := int(read16(data[:2]))
		saltLength := int(read16(data[2:]))
		if uint64(hashCount) > uint64(maxInt)/2 ||
			uint64(4)+uint64(hashCount)*2+uint64(saltLength) != uint64(len(data)) {
			return ErrMalformed
		}
	case NegotiateContextEncryption:
		if len(data) < 2 {
			return ErrMalformed
		}
		cipherCount := int(read16(data[:2]))
		if uint64(cipherCount) > uint64(maxInt)/2 ||
			uint64(2)+uint64(cipherCount)*2 != uint64(len(data)) {
			return ErrMalformed
		}
	case NegotiateContextSigning:
		if len(data) != 4 {
			return ErrMalformed
		}
	}
	return nil
}

func negotiateRequestSize(request *NegotiateRequest) (int, error) {
	dialectBytes, err := negotiateDialectByteSize(request)
	if err != nil {
		return 0, err
	}
	size := negotiateRequestFixed + dialectBytes
	if len(request.Contexts) > 0 || len(request.NegotiateContextData) > 0 {
		aligned, err := safeAlignUp(size, ContextAlignment)
		if err != nil {
			return 0, err
		}
		contextSize, err := negotiateContextListSize(request.Contexts, request.NegotiateContextData)
		if err != nil {
			return 0, err
		}
		if uint64(aligned)+uint64(contextSize) > uint64(maxInt) {
			return 0, ErrLengthOverflow
		}
		size = aligned + contextSize
	}
	return size, nil
}

func negotiateResponseSize(response *NegotiateResponse) (int, error) {
	size := negotiateResponseFixed + len(response.SecurityBlob)
	if len(response.Contexts) > 0 || len(response.NegotiateContextData) > 0 {
		aligned, err := safeAlignUp(size, ContextAlignment)
		if err != nil {
			return 0, err
		}
		contextSize, err := negotiateContextListSize(response.Contexts, response.NegotiateContextData)
		if err != nil {
			return 0, err
		}
		if uint64(aligned)+uint64(contextSize) > uint64(maxInt) {
			return 0, ErrLengthOverflow
		}
		size = aligned + contextSize
		if len(response.Contexts) > 0 {
			size += negotiateContextFixed
		}
	}
	return size, nil
}

func negotiateDialectByteSize(request *NegotiateRequest) (int, error) {
	if len(request.Dialects) > 0 {
		if uint64(len(request.Dialects))*2 > uint64(maxInt) {
			return 0, ErrLengthOverflow
		}
		return len(request.Dialects) * 2, nil
	}
	return len(request.DialectData), nil
}

func negotiateContextListSize(contexts []NegotiateContext, raw []byte) (int, error) {
	if len(raw) > 0 {
		return len(raw), nil
	}
	size := 0
	for _, context := range contexts {
		alignedLength, err := safeAlignUp(len(context.Data), ContextAlignment)
		if err != nil {
			return 0, err
		}
		nextSize := negotiateContextFixed + alignedLength
		if uint64(size)+uint64(nextSize) > uint64(maxInt) {
			return 0, ErrLengthOverflow
		}
		size += nextSize
	}
	return size, nil
}

func marshalNegotiateRequest(request *NegotiateRequest, payload []byte) error {
	if len(request.ClientGUID) != 16 {
		return ErrMalformed
	}
	dialectBytes, err := negotiateDialectByteSize(request)
	if err != nil {
		return err
	}
	contextOffset := 0
	if len(request.Contexts) > 0 || len(request.NegotiateContextData) > 0 {
		aligned, err := safeAlignUp(negotiateRequestFixed+dialectBytes, ContextAlignment)
		if err != nil {
			return err
		}
		contextOffset = HeaderSize + aligned
	}
	if dialectBytes > maxInt-1 || contextOffset > 0xffffffff {
		return ErrLengthOverflow
	}

	put16(payload[:2], 36)
	put16(payload[2:4], uint16(dialectBytes/2))
	put16(payload[4:6], request.SecurityMode)
	put16(payload[6:8], 0)
	put32(payload[8:12], request.Capabilities)
	copy(payload[12:28], request.ClientGUID)
	put32(payload[28:32], uint32(contextOffset))

	if len(request.Dialects) > 0 {
		for index, dialect := range request.Dialects {
			put16(payload[negotiateRequestFixed+index*2:], dialect)
		}
	} else {
		copy(payload[negotiateRequestFixed:], request.DialectData)
	}

	if contextOffset != 0 {
		return marshalNegotiateContextList(payload[contextOffset-HeaderSize:], request.Contexts, request.NegotiateContextData, false)
	}
	return nil
}

func marshalNegotiateResponse(response *NegotiateResponse, payload []byte) error {
	if len(response.ServerGUID) != 16 {
		return ErrMalformed
	}
	securityOffset := 0
	if len(response.SecurityBlob) > 0 {
		securityOffset = HeaderSize + negotiateResponseFixed
	}
	contextOffset := 0
	contextRelative := len(payload)
	if len(response.Contexts) > 0 || len(response.NegotiateContextData) > 0 {
		var err error
		contextRelative, err = safeAlignUp(negotiateResponseFixed+len(response.SecurityBlob), ContextAlignment)
		if err != nil {
			return err
		}
		contextOffset = HeaderSize + contextRelative
	}
	if len(response.SecurityBlob) > 0xffff || securityOffset > 0xffff || contextOffset > 0xffffffff {
		return ErrLengthOverflow
	}

	put16(payload[:2], 65)
	put16(payload[2:4], response.SecurityMode)
	put16(payload[4:6], response.DialectRevision)
	put16(payload[6:8], response.NegotiateContextCount)
	copy(payload[8:24], response.ServerGUID)
	put32(payload[24:28], response.Capabilities)
	put32(payload[28:32], response.MaxTransactSize)
	put32(payload[32:36], response.MaxReadSize)
	put32(payload[36:40], response.MaxWriteSize)
	put64(payload[40:48], response.SystemTime)
	put64(payload[48:56], response.ServerStartTime)
	put16(payload[56:58], uint16(securityOffset))
	put16(payload[58:60], uint16(len(response.SecurityBlob)))
	put32(payload[60:64], uint32(contextOffset))
	copy(payload[negotiateResponseFixed:], response.SecurityBlob)

	if contextOffset != 0 {
		if err := marshalNegotiateContextList(payload[contextRelative:], response.Contexts, response.NegotiateContextData, true); err != nil {
			return err
		}
	}
	return nil
}

func marshalNegotiateContextList(dst []byte, contexts []NegotiateContext, raw []byte, addTerminator bool) error {
	if len(raw) > 0 {
		copy(dst, raw)
		return nil
	}

	pos := 0
	for index, context := range contexts {
		dataLength := len(context.Data)
		alignedLength, err := safeAlignUp(dataLength, ContextAlignment)
		if err != nil {
			return err
		}
		entryEnd := pos + negotiateContextFixed + alignedLength
		if entryEnd > len(dst) {
			return ErrLengthOverflow
		}
		next := 0
		if index != len(contexts)-1 {
			next = entryEnd - pos
		}
		put32(dst[pos:], uint32(next))
		put16(dst[pos+4:], context.Type)
		put16(dst[pos+6:], uint16(dataLength))
		copy(dst[pos+negotiateContextFixed:], context.Data)
		pos = entryEnd
	}
	if addTerminator {
		if pos+negotiateContextFixed > len(dst) {
			return ErrLengthOverflow
		}
		pos += negotiateContextFixed
	}
	if pos != len(dst) {
		return ErrMalformed
	}
	return nil
}
