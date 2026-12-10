package ads

import "errors"

// MarshalBinary encodes the frame to its AMS/TCP wire representation.
func (f *Frame) MarshalBinary() ([]byte, error) {
	return f.marshal(DefaultMaxPayload)
}

// MarshalBinaryWithLimit encodes the frame using an explicit declared-payload
// limit. A non-positive limit disables the check.
func (f *Frame) MarshalBinaryWithLimit(limit int) ([]byte, error) {
	return f.marshal(limit)
}

func (f *Frame) marshal(limit int) ([]byte, error) {
	flags := f.Flags
	if flags == 0 {
		flags = FlagADS
	}
	if flags&^knownFlagMask != 0 {
		return nil, ErrFlags
	}

	var dataArea []byte
	switch f.TCPCommand {
	case CmdAMSNoData:
		if flags&FlagADS != 0 || flags&FlagNoADS == 0 {
			return nil, ErrFlags
		}
		if err := checkLimit(uint32(len(f.Data)), limit); err != nil {
			return nil, err
		}
		dataArea = append(dataArea, f.Data...)
	case CmdAMSCommand:
		if flags&FlagNoADS != 0 || flags&FlagADS == 0 {
			return nil, ErrFlags
		}
		if f.Payload == nil {
			return nil, errors.New("ads: ADS frame requires a payload")
		}
		cmd := f.Command
		if cmd == 0 {
			cmd = f.Payload.ADSCommand()
		} else if cmd != f.Payload.ADSCommand() {
			return nil, errors.New("ads: frame command id does not match payload")
		}
		body, err := f.Payload.marshal(nil)
		if err != nil {
			return nil, err
		}
		if err := checkLimit(uint32(len(body)), limit); err != nil {
			return nil, err
		}
		stateFlags := f.StateFlags
		if stateFlags == 0 {
			if _, ok := f.Payload.(adSResponse); ok {
				stateFlags = FlagResponse
			}
		}
		dataArea = make([]byte, 0, adsHeaderLen+len(body))
		dataArea = appendU16(dataArea, cmd)
		dataArea = appendU16(dataArea, stateFlags)
		dataArea = appendU32(dataArea, uint32(len(body)))
		dataArea = appendU32(dataArea, f.Error)
		dataArea = appendU32(dataArea, f.InvokeID)
		dataArea = append(dataArea, body...)
	default:
		return nil, errors.New("ads: unknown AMS/TCP command id")
	}

	routesLen := 2 * routePartLen
	if err := checkLimit(uint32(len(dataArea)+routesLen), limit); err != nil {
		return nil, err
	}

	out := make([]byte, 0, minFrameLen+len(dataArea))
	out = appendU16(out, 0) // reserved, always zero
	out = appendU16(out, f.TCPCommand)
	out = appendU16(out, flags)
	out = appendU32(out, uint32(dataLenFieldLen+routesLen+len(dataArea)))
	out = append(out, f.Target.NetID[:]...)
	out = appendU16(out, f.Target.Port)
	out = append(out, f.Source.NetID[:]...)
	out = appendU16(out, f.Source.Port)
	out = append(out, dataArea...)
	return out, nil
}

// UnmarshalFrame decodes one complete AMS/TCP frame using the default payload
// limit. The input must contain exactly one frame.
func UnmarshalFrame(data []byte) (*Frame, error) {
	return unmarshalFrame(data, DefaultMaxPayload)
}

// UnmarshalFrameWithLimit decodes one complete frame with an explicit payload
// limit. A non-positive limit disables declared-length checks.
func UnmarshalFrameWithLimit(data []byte, limit int) (*Frame, error) {
	return unmarshalFrame(data, limit)
}

func unmarshalFrame(data []byte, limit int) (*Frame, error) {
	if len(data) < envelopeLen {
		return nil, ErrTruncated
	}
	if le.Uint16(data[0:]) != 0 {
		return nil, ErrReserved
	}
	tcpCommand := le.Uint16(data[2:])
	flags := le.Uint16(data[4:])
	if flags&^knownFlagMask != 0 {
		return nil, ErrFlags
	}
	switch tcpCommand {
	case CmdAMSCommand:
		if flags&FlagADS == 0 || flags&FlagNoADS != 0 {
			return nil, ErrFlags
		}
	case CmdAMSNoData:
		if flags&FlagNoADS == 0 || flags&FlagADS != 0 {
			return nil, ErrFlags
		}
	default:
		return nil, errors.New("ads: unknown AMS/TCP command id")
	}

	outerLen := le.Uint32(data[6:])
	if uint64(outerLen) != uint64(len(data))-tcpHeaderLen {
		return nil, ErrLengthMismatch
	}
	if outerLen < 2*routePartLen {
		return nil, ErrLengthMismatch
	}
	if err := checkLimit(outerLen, limit); err != nil {
		return nil, err
	}

	f := &Frame{TCPCommand: tcpCommand, Flags: flags}
	pos := tcpHeaderLen + dataLenFieldLen
	copy(f.Target.NetID[:], data[pos:pos+netIDLen])
	pos += netIDLen
	f.Target.Port = le.Uint16(data[pos:])
	pos += amsPortLen
	copy(f.Source.NetID[:], data[pos:pos+netIDLen])
	pos += netIDLen
	f.Source.Port = le.Uint16(data[pos:])
	pos += amsPortLen

	dataArea := data[adsHeaderOffset:]
	// outerLen counts from the length field itself (byte 6); dataArea starts
	// after the 4 length bytes and the 16 routing bytes.
	if len(dataArea) != int(outerLen)-dataLenFieldLen-2*routePartLen {
		return nil, ErrLengthMismatch
	}

	if tcpCommand == CmdAMSNoData {
		// NoData frames carry raw bytes directly after the routing addresses;
		// there is no 16-byte ADS command header.
		f.Data = append([]byte(nil), dataArea...)
		return f, nil
	}

	if len(data) < minFrameLen {
		return nil, ErrTruncated
	}
	if len(dataArea) < adsHeaderLen {
		return nil, ErrTruncated
	}
	f.Command = le.Uint16(dataArea[0:])
	f.StateFlags = le.Uint16(dataArea[2:])
	innerLen := le.Uint32(dataArea[4:])
	f.Error = le.Uint32(dataArea[8:])
	f.InvokeID = le.Uint32(dataArea[12:])
	if innerLen != uint32(len(dataArea))-adsHeaderLen {
		return nil, ErrLengthMismatch
	}
	if err := checkLimit(innerLen, limit); err != nil {
		return nil, err
	}

	payload, err := parsePayload(f.Command, f.StateFlags&FlagResponse != 0, dataArea[adsHeaderLen:], limit)
	if err != nil {
		return nil, err
	}
	f.Payload = payload
	return f, nil
}
