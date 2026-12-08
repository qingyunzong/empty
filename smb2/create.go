package smb2

const (
	createRequestFixed  = 60
	createResponseFixed = 68
	createContextFixed  = 16
)

func decodeCreateRequest(payload []byte) (*CreateRequest, error) {
	if len(payload) < createRequestFixed {
		return nil, ErrTruncated
	}

	nameOffset := int(read32(payload[44:]))
	nameLength := int(read32(payload[48:]))
	contextOffset := int(read32(payload[52:]))
	contextLength := int(read32(payload[56:]))
	if uint64(nameOffset) > uint64(maxInt) || uint64(contextOffset) > uint64(maxInt) {
		return nil, ErrOffsetOverflow
	}
	if uint64(nameLength) > uint64(maxInt) || uint64(contextLength) > uint64(maxInt) {
		return nil, ErrLengthOverflow
	}
	contextRelative := len(payload)

	request := &CreateRequest{
		SecurityFlags:        payload[2],
		RequestedOplockLevel: payload[3],
		ImpersonationLevel:   read32(payload[4:]),
		SmbCreateFlags:       read64(payload[8:]),
		Reserved:             read64(payload[16:]),
		DesiredAccess:        read32(payload[24:]),
		FileAttributes:       read32(payload[28:]),
		ShareAccess:          read32(payload[32:]),
		CreateDisposition:    read32(payload[36:]),
		CreateOptions:        read32(payload[40:]),
	}

	if nameLength > 0 {
		if nameOffset < HeaderSize {
			return nil, ErrOffsetOverflow
		}
		if nameOffset < HeaderSize+createRequestFixed {
			return nil, ErrOffsetOverflow
		}
		nameRelative := nameOffset - HeaderSize
		if !fit(payload, nameRelative, nameLength) {
			return nil, ErrLengthOverflow
		}
		request.Name = payload[nameRelative : nameRelative+nameLength]
		contextRelative = nameRelative + nameLength
	} else if nameOffset != 0 {
		return nil, ErrMalformed
	}

	if contextLength > 0 {
		if contextOffset < HeaderSize {
			return nil, ErrOffsetOverflow
		}
		if contextOffset == 0 || !aligned(contextOffset) || contextOffset < HeaderSize+createRequestFixed {
			return nil, ErrUnalignedContext
		}
		contextRelative = contextOffset - HeaderSize
		if contextRelative < createRequestFixed || !fit(payload, contextRelative, contextLength) {
			return nil, ErrLengthOverflow
		}
		if nameLength > 0 && contextRelative < (nameOffset-HeaderSize)+nameLength {
			return nil, ErrMalformed
		}
		contexts, raw, err := decodeCreateContextList(payload[contextRelative : contextRelative+contextLength])
		if err != nil {
			return nil, err
		}
		if len(raw) != contextLength {
			return nil, ErrMalformed
		}
		request.Contexts = contexts
		request.CreateContextData = payload[contextRelative : contextRelative+contextLength]
	} else if contextOffset != 0 {
		return nil, ErrMalformed
	}

	return request, nil
}

func decodeCreateResponse(payload []byte) (*CreateResponse, error) {
	if len(payload) < createResponseFixed {
		return nil, ErrTruncated
	}

	contextOffset := int(read32(payload[60:]))
	contextLength := int(read32(payload[64:]))
	if uint64(contextOffset) > uint64(maxInt) {
		return nil, ErrOffsetOverflow
	}
	if uint64(contextLength) > uint64(maxInt) {
		return nil, ErrLengthOverflow
	}
	response := &CreateResponse{
		OplockLevel:    payload[2],
		ResponseAction: payload[3],
		CreationTime:   read64(payload[4:]),
		LastAccessTime: read64(payload[12:]),
		LastWriteTime:  read64(payload[20:]),
		ChangeTime:     read64(payload[28:]),
		AllocationSize: read64(payload[36:]),
		EndOfFile:      read64(payload[44:]),
		FileAttributes: read32(payload[52:]),
		Reserved2:      read32(payload[56:]),
	}

	if contextLength > 0 {
		if contextOffset < HeaderSize {
			return nil, ErrOffsetOverflow
		}
		if contextOffset == 0 || !aligned(contextOffset) || contextOffset < HeaderSize+createResponseFixed {
			return nil, ErrUnalignedContext
		}
		contextRelative := contextOffset - HeaderSize
		if !fit(payload, contextRelative, contextLength) {
			return nil, ErrLengthOverflow
		}
		contexts, raw, err := decodeCreateContextList(payload[contextRelative : contextRelative+contextLength])
		if err != nil {
			return nil, err
		}
		if len(raw) != contextLength {
			return nil, ErrMalformed
		}
		response.Contexts = contexts
		response.CreateContextData = payload[contextRelative : contextRelative+contextLength]
	} else if contextOffset != 0 {
		return nil, ErrMalformed
	}

	return response, nil
}

func decodeCreateContextList(region []byte) ([]CreateContext, []byte, error) {
	if len(region) == 0 {
		return nil, nil, nil
	}

	contexts := make([]CreateContext, 0, len(region)/(createContextFixed+ContextAlignment))
	pos := 0
	for pos < len(region) {
		if !fit(region, pos, createContextFixed) {
			return nil, nil, ErrTruncated
		}
		next := int(read32(region[pos:]))
		nameOffset := int(read16(region[pos+4:]))
		nameLength := int(read16(region[pos+6:]))
		dataOffset := int(read16(region[pos+10:]))
		dataLength := int(read32(region[pos+12:]))
		alignedNameLength, err := safeAlignUp(nameLength, ContextAlignment)
		if err != nil {
			return nil, nil, err
		}
		alignedDataLength, err := safeAlignUp(dataLength, ContextAlignment)
		if err != nil {
			return nil, nil, err
		}

		expectedNameOffset := 0
		if nameLength > 0 {
			expectedNameOffset = createContextFixed
		}
		expectedDataOffset := 0
		if dataLength > 0 {
			expectedDataOffset = createContextFixed + alignedNameLength
		}
		if nameOffset != expectedNameOffset || dataOffset != expectedDataOffset {
			return nil, nil, ErrMalformed
		}

		entryEnd := pos + createContextFixed + alignedNameLength + alignedDataLength
		if entryEnd > len(region) {
			return nil, nil, ErrLengthOverflow
		}
		contexts = append(contexts, CreateContext{
			Name: region[pos+nameOffset : pos+nameOffset+nameLength],
			Data: region[pos+dataOffset : pos+dataOffset+dataLength],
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

	if pos != len(region) {
		return nil, nil, ErrMalformed
	}
	return contexts, region, nil
}

func createRequestSize(request *CreateRequest) (int, error) {
	size := createRequestFixed + len(request.Name)
	if len(request.Contexts) > 0 || len(request.CreateContextData) > 0 {
		aligned, err := safeAlignUp(size, ContextAlignment)
		if err != nil {
			return 0, err
		}
		contextSize, err := createContextListSize(request.Contexts, request.CreateContextData)
		if err != nil {
			return 0, err
		}
		if uint64(aligned)+uint64(contextSize) > uint64(maxInt) {
			return 0, ErrLengthOverflow
		}
		size = aligned + contextSize
	}
	if uint64(size) > uint64(maxInt) {
		return 0, ErrLengthOverflow
	}
	return size, nil
}

func createResponseSize(response *CreateResponse) (int, error) {
	size := createResponseFixed
	if len(response.Contexts) > 0 || len(response.CreateContextData) > 0 {
		aligned, err := safeAlignUp(size, ContextAlignment)
		if err != nil {
			return 0, err
		}
		contextSize, err := createContextListSize(response.Contexts, response.CreateContextData)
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

func createContextListSize(contexts []CreateContext, raw []byte) (int, error) {
	if len(raw) > 0 {
		return len(raw), nil
	}
	size := 0
	for _, context := range contexts {
		alignedName, err := safeAlignUp(len(context.Name), ContextAlignment)
		if err != nil {
			return 0, err
		}
		alignedData, err := safeAlignUp(len(context.Data), ContextAlignment)
		if err != nil {
			return 0, err
		}
		nextSize := createContextFixed + alignedName + alignedData
		if uint64(size)+uint64(nextSize) > uint64(maxInt) {
			return 0, ErrLengthOverflow
		}
		size += nextSize
	}
	return size, nil
}

func marshalCreateRequest(request *CreateRequest, payload []byte) error {
	nameOffset := 0
	nameLength := len(request.Name)
	if nameLength > 0 {
		nameOffset = HeaderSize + createRequestFixed
	}

	contextOffset := 0
	contextLength := 0
	contextRelative := len(payload)
	if len(request.Contexts) > 0 || len(request.CreateContextData) > 0 {
		var err error
		contextRelative, err = safeAlignUp(createRequestFixed+nameLength, ContextAlignment)
		if err != nil {
			return err
		}
		contextOffset = HeaderSize + contextRelative
		var sizeErr error
		contextLength, sizeErr = createContextListSize(request.Contexts, request.CreateContextData)
		if sizeErr != nil {
			return sizeErr
		}
	}
	if nameOffset > 0xffffffff || nameLength > 0xffffffff || contextOffset > 0xffffffff || contextLength > 0xffffffff {
		return ErrLengthOverflow
	}

	put16(payload[:2], 57)
	payload[2] = request.SecurityFlags
	payload[3] = request.RequestedOplockLevel
	put32(payload[4:], request.ImpersonationLevel)
	put64(payload[8:], request.SmbCreateFlags)
	put64(payload[16:], request.Reserved)
	put32(payload[24:], request.DesiredAccess)
	put32(payload[28:], request.FileAttributes)
	put32(payload[32:], request.ShareAccess)
	put32(payload[36:], request.CreateDisposition)
	put32(payload[40:], request.CreateOptions)
	put32(payload[44:], uint32(nameOffset))
	put32(payload[48:], uint32(nameLength))
	put32(payload[52:], uint32(contextOffset))
	put32(payload[56:], uint32(contextLength))
	copy(payload[createRequestFixed:], request.Name)

	if contextOffset != 0 {
		return marshalCreateContextList(payload[contextRelative:], request.Contexts, request.CreateContextData)
	}
	return nil
}

func marshalCreateResponse(response *CreateResponse, payload []byte) error {
	contextOffset := 0
	contextLength := 0
	contextRelative := len(payload)
	if len(response.Contexts) > 0 || len(response.CreateContextData) > 0 {
		var err error
		contextRelative, err = safeAlignUp(createResponseFixed, ContextAlignment)
		if err != nil {
			return err
		}
		contextOffset = HeaderSize + contextRelative
		var sizeErr error
		contextLength, sizeErr = createContextListSize(response.Contexts, response.CreateContextData)
		if sizeErr != nil {
			return sizeErr
		}
	}
	if contextOffset > 0xffffffff || contextLength > 0xffffffff {
		return ErrLengthOverflow
	}

	put16(payload[:2], 89)
	payload[2] = response.OplockLevel
	payload[3] = response.ResponseAction
	put64(payload[4:], response.CreationTime)
	put64(payload[12:], response.LastAccessTime)
	put64(payload[20:], response.LastWriteTime)
	put64(payload[28:], response.ChangeTime)
	put64(payload[36:], response.AllocationSize)
	put64(payload[44:], response.EndOfFile)
	put32(payload[52:], response.FileAttributes)
	put32(payload[56:], response.Reserved2)
	put32(payload[60:], uint32(contextOffset))
	put32(payload[64:], uint32(contextLength))

	if contextOffset != 0 {
		return marshalCreateContextList(payload[contextRelative:], response.Contexts, response.CreateContextData)
	}
	return nil
}

func marshalCreateContextList(dst []byte, contexts []CreateContext, raw []byte) error {
	if len(raw) > 0 {
		copy(dst, raw)
		return nil
	}

	pos := 0
	for index, context := range contexts {
		nameLength := len(context.Name)
		dataLength := len(context.Data)
		alignedNameLength, err := safeAlignUp(nameLength, ContextAlignment)
		if err != nil {
			return err
		}
		alignedDataLength, err := safeAlignUp(dataLength, ContextAlignment)
		if err != nil {
			return err
		}
		nameOffset := 0
		if nameLength > 0 {
			nameOffset = createContextFixed
		}
		dataOffset := 0
		if dataLength > 0 {
			dataOffset = createContextFixed + alignedNameLength
		}
		entryEnd := pos + createContextFixed + alignedNameLength + alignedDataLength
		if entryEnd > len(dst) {
			return ErrLengthOverflow
		}

		next := 0
		if index != len(contexts)-1 {
			next = entryEnd - pos
		}
		put32(dst[pos:], uint32(next))
		put16(dst[pos+4:], uint16(nameOffset))
		put16(dst[pos+6:], uint16(nameLength))
		put16(dst[pos+8:], 0)
		put16(dst[pos+10:], uint16(dataOffset))
		put32(dst[pos+12:], uint32(dataLength))
		copy(dst[pos+nameOffset:], context.Name)
		copy(dst[pos+dataOffset:], context.Data)
		pos = entryEnd
	}
	if pos != len(dst) {
		return ErrMalformed
	}
	return nil
}
