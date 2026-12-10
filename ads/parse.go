package ads

import "errors"

func parsePayload(command uint16, isResponse bool, body []byte, limit int) (Payload, error) {
	c := &cursor{b: body}
	switch command {
	case CmdReadDeviceInfo:
		return parseReadDeviceInfo(c, isResponse)
	case CmdRead:
		return parseRead(c, isResponse, limit)
	case CmdWrite:
		return parseWrite(c, isResponse, limit)
	case CmdReadState:
		return parseReadState(c, isResponse)
	case CmdWriteControl:
		return parseWriteControl(c, isResponse, limit)
	case CmdAddDeviceNotification:
		return parseAddNotification(c, isResponse, limit)
	case CmdDelDeviceNotification:
		return parseDelNotification(c, isResponse)
	case CmdDeviceNotification:
		return parseDeviceNotification(c, isResponse, limit)
	case CmdReadWrite:
		return parseReadWrite(c, isResponse, limit)
	default:
		return nil, ErrUnknownCommand
	}
}

func parseReadDeviceInfo(c *cursor, isResponse bool) (Payload, error) {
	if !isResponse {
		if c.remaining() != 0 {
			return nil, ErrLengthMismatch
		}
		return &ReadDeviceInfoRequest{}, nil
	}
	major, err := c.u8()
	if err != nil {
		return nil, err
	}
	minor, err := c.u8()
	if err != nil {
		return nil, err
	}
	build, err := c.u16()
	if err != nil {
		return nil, err
	}
	raw, err := c.bytes(16)
	if err != nil {
		return nil, err
	}
	if c.remaining() != 0 {
		return nil, ErrLengthMismatch
	}
	name := raw
	for i, b := range name {
		if b == 0 {
			name = name[:i]
			// All remaining bytes must be zero padding.
			for _, tail := range raw[i:] {
				if tail != 0 {
					return nil, ErrInvalid
				}
			}
			break
		}
	}
	return &ReadDeviceInfoResponse{
		MajorVersion: major,
		MinorVersion: minor,
		VersionBuild: build,
		DeviceName:   string(name),
	}, nil
}

func parseRead(c *cursor, isResponse bool, limit int) (Payload, error) {
	if !isResponse {
		group, err := c.u32()
		if err != nil {
			return nil, err
		}
		offset, err := c.u32()
		if err != nil {
			return nil, err
		}
		length, err := c.u32()
		if err != nil {
			return nil, err
		}
		if c.remaining() != 0 {
			return nil, ErrLengthMismatch
		}
		if err := checkLimit(length, limit); err != nil {
			return nil, err
		}
		return &ReadRequest{IndexGroup: group, IndexOffset: offset, Length: length}, nil
	}
	result, err := c.u32()
	if err != nil {
		return nil, err
	}
	declared, err := c.u32()
	if err != nil {
		return nil, err
	}
	if err := checkLimit(declared, limit); err != nil {
		return nil, err
	}
	data, err := c.bytes(int(declared))
	if err != nil {
		return nil, err
	}
	if c.remaining() != 0 {
		return nil, ErrLengthMismatch
	}
	return &ReadResponse{Result: result, Data: data}, nil
}

func parseWrite(c *cursor, isResponse bool, limit int) (Payload, error) {
	if isResponse {
		result, err := c.u32()
		if err != nil {
			return nil, err
		}
		if c.remaining() != 0 {
			return nil, ErrLengthMismatch
		}
		return &WriteResponse{Result: result}, nil
	}
	group, err := c.u32()
	if err != nil {
		return nil, err
	}
	offset, err := c.u32()
	if err != nil {
		return nil, err
	}
	declared, err := c.u32()
	if err != nil {
		return nil, err
	}
	if err := checkLimit(declared, limit); err != nil {
		return nil, err
	}
	data, err := c.bytes(int(declared))
	if err != nil {
		return nil, err
	}
	if c.remaining() != 0 {
		return nil, ErrLengthMismatch
	}
	return &WriteRequest{IndexGroup: group, IndexOffset: offset, Data: data}, nil
}

func parseReadState(c *cursor, isResponse bool) (Payload, error) {
	if !isResponse {
		if c.remaining() != 0 {
			return nil, ErrLengthMismatch
		}
		return &ReadStateRequest{}, nil
	}
	adsState, err := c.u16()
	if err != nil {
		return nil, err
	}
	deviceState, err := c.u16()
	if err != nil {
		return nil, err
	}
	if c.remaining() != 0 {
		return nil, ErrLengthMismatch
	}
	return &ReadStateResponse{ADSState: adsState, DeviceState: deviceState}, nil
}

func parseWriteControl(c *cursor, isResponse bool, limit int) (Payload, error) {
	if isResponse {
		result, err := c.u32()
		if err != nil {
			return nil, err
		}
		if c.remaining() != 0 {
			return nil, ErrLengthMismatch
		}
		return &WriteControlResponse{Result: result}, nil
	}
	adsState, err := c.u16()
	if err != nil {
		return nil, err
	}
	deviceState, err := c.u16()
	if err != nil {
		return nil, err
	}
	declared, err := c.u32()
	if err != nil {
		return nil, err
	}
	if err := checkLimit(declared, limit); err != nil {
		return nil, err
	}
	data, err := c.bytes(int(declared))
	if err != nil {
		return nil, err
	}
	if c.remaining() != 0 {
		return nil, ErrLengthMismatch
	}
	return &WriteControlRequest{ADSState: adsState, DeviceState: deviceState, Data: data}, nil
}

var errEmptyNotification = errors.New("ads: notification frame contains no stamps")
