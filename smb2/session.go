package smb2

const (
	sessionRequestFixed  = 25
	sessionResponseFixed = 9

	SessionFlagIsGuest            uint16 = 0x0001
	SessionFlagIsNull             uint16 = 0x0002
	SessionFlagRequiresEncryption uint16 = 0x0004

	StatusSuccess            uint32 = 0x00000000
	StatusMoreProcessing     uint32 = 0x00000102
	StatusLogonFailure       uint32 = 0xC000006D
	StatusUserSessionDeleted uint32 = 0xC0000203
)

type SessionState uint32

const (
	SessionStateUnknown SessionState = iota
	SessionStateInProgress
	SessionStateEstablished
	SessionStateFailed
	SessionStateDeleted
)

func StateFromStatus(status uint32) SessionState {
	switch status {
	case StatusSuccess:
		return SessionStateEstablished
	case StatusMoreProcessing:
		return SessionStateInProgress
	case StatusLogonFailure:
		return SessionStateFailed
	case StatusUserSessionDeleted:
		return SessionStateDeleted
	default:
		return SessionStateUnknown
	}
}

func (c Command) SessionState() SessionState {
	return StateFromStatus(c.Status)
}

func decodeSessionSetupRequest(payload []byte) (*SessionSetupRequest, error) {
	if len(payload) < sessionRequestFixed {
		return nil, ErrTruncated
	}

	securityOffset := int(read32(payload[16:]))
	securityLength := int(read32(payload[20:]))
	if uint64(securityOffset) > uint64(maxInt) {
		return nil, ErrOffsetOverflow
	}
	if uint64(securityLength) > uint64(maxInt) {
		return nil, ErrLengthOverflow
	}
	request := &SessionSetupRequest{
		SecurityMode: read16(payload[2:]),
		Capabilities: read32(payload[4:]),
		Channel:      read32(payload[8:]),
		PreviousID:   read64(payload[12:]),
	}

	if securityLength > 0 {
		if securityOffset < HeaderSize {
			return nil, ErrOffsetOverflow
		}
		if securityOffset < HeaderSize+sessionRequestFixed {
			return nil, ErrOffsetOverflow
		}
		relative := securityOffset - HeaderSize
		if !fit(payload, relative, securityLength) {
			return nil, ErrLengthOverflow
		}
		request.SecurityBlob = payload[relative : relative+securityLength]
	} else if securityOffset != 0 {
		return nil, ErrMalformed
	}

	return request, nil
}

func decodeSessionSetupResponse(payload []byte) (*SessionSetupResponse, error) {
	if len(payload) < sessionResponseFixed {
		return nil, ErrTruncated
	}

	securityOffset := int(read16(payload[4:]))
	securityLength := int(read16(payload[6:]))
	if uint64(securityOffset) > uint64(maxInt) {
		return nil, ErrOffsetOverflow
	}
	if uint64(securityLength) > uint64(maxInt) {
		return nil, ErrLengthOverflow
	}
	response := &SessionSetupResponse{
		SessionFlags: read16(payload[2:]),
	}

	if securityLength > 0 {
		if securityOffset < HeaderSize {
			return nil, ErrOffsetOverflow
		}
		if securityOffset < HeaderSize+sessionResponseFixed {
			return nil, ErrOffsetOverflow
		}
		relative := securityOffset - HeaderSize
		if !fit(payload, relative, securityLength) {
			return nil, ErrLengthOverflow
		}
		response.SecurityBlob = payload[relative : relative+securityLength]
	} else if securityOffset != 0 {
		return nil, ErrMalformed
	}

	return response, nil
}

func sessionSetupRequestSize(request *SessionSetupRequest) int {
	return sessionRequestFixed + len(request.SecurityBlob)
}

func sessionSetupResponseSize(response *SessionSetupResponse) int {
	return sessionResponseFixed + len(response.SecurityBlob)
}

func marshalSessionSetupRequest(request *SessionSetupRequest, payload []byte) error {
	securityOffset := 0
	if len(request.SecurityBlob) > 0 {
		securityOffset = HeaderSize + sessionRequestFixed
	}
	if len(request.SecurityBlob) > 0xffffffff || securityOffset > 0xffffffff {
		return ErrLengthOverflow
	}

	put16(payload[:2], 25)
	put16(payload[2:], request.SecurityMode)
	put32(payload[4:], request.Capabilities)
	put32(payload[8:], request.Channel)
	put64(payload[12:], request.PreviousID)
	put32(payload[16:], uint32(securityOffset))
	put32(payload[20:], uint32(len(request.SecurityBlob)))
	copy(payload[sessionRequestFixed:], request.SecurityBlob)
	return nil
}

func marshalSessionSetupResponse(response *SessionSetupResponse, payload []byte) error {
	securityOffset := 0
	if len(response.SecurityBlob) > 0 {
		securityOffset = HeaderSize + sessionResponseFixed
	}
	if len(response.SecurityBlob) > 0xffff || securityOffset > 0xffff {
		return ErrLengthOverflow
	}

	put16(payload[:2], 9)
	put16(payload[2:], response.SessionFlags)
	put16(payload[4:], uint16(securityOffset))
	put16(payload[6:], uint16(len(response.SecurityBlob)))
	copy(payload[sessionResponseFixed:], response.SecurityBlob)
	return nil
}
