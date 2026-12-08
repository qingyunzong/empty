package smb2

const (
	CommandNegotiate      uint16 = 0x0000
	CommandSessionSetup   uint16 = 0x0001
	CommandLogoff         uint16 = 0x0002
	CommandTreeConnect    uint16 = 0x0003
	CommandTreeDisconnect uint16 = 0x0004
	CommandCreate         uint16 = 0x0005
	CommandClose          uint16 = 0x0006
	CommandFlush          uint16 = 0x0007
	CommandRead           uint16 = 0x0008
	CommandWrite          uint16 = 0x0009
)

func DecodeFrame(input []byte) (Frame, error) {
	if len(input) < HeaderSize {
		return Frame{}, ErrTruncated
	}

	count := 0
	for offset := 0; offset < len(input); {
		if len(input)-offset < HeaderSize {
			return Frame{}, ErrTruncated
		}
		if read32(input[offset:offset+4]) != ProtocolSMB2 {
			return Frame{}, ErrMalformed
		}
		flags := read32(input[offset+16:])
		if flags&^0x3000000f != 0 {
			return Frame{}, ErrMalformed
		}
		next := int(read32(input[offset+20:]))
		if next != 0 {
			if next&(ContextAlignment-1) != 0 {
				return Frame{}, ErrUnalignedLink
			}
			if offset != 0 && next <= offset {
				return Frame{}, ErrCircularLink
			}
			if uint64(offset)+uint64(next) > uint64(len(input)) {
				return Frame{}, ErrCircularLink
			}
			if next < HeaderSize {
				return Frame{}, ErrCircularLink
			}
		}
		count++
		if next == 0 {
			break
		}
		offset += next
	}

	commands := make([]Command, 0, count)
	start := 0
	for index := 0; index < count; index++ {
		end := len(input)
		next := int(read32(input[start+20:]))
		if next != 0 {
			if index == count-1 {
				return Frame{}, ErrCircularLink
			}
			end = start + next
		}

		command, err := decodeCommand(input[start:end])
		if err != nil {
			return Frame{}, err
		}
		command.NextCommand = uint32(next)
		commands = append(commands, command)

		start += next
	}

	return Frame{Commands: commands}, nil
}

func decodeCommand(input []byte) (Command, error) {
	if read32(input[:4]) != ProtocolSMB2 {
		return Command{}, ErrMalformed
	}
	if read16(input[6:]) != 64 || read16(input[10:]) != 0 || read16(input[18:]) != 0 || read32(input[44:]) != 0 || read64(input[48:]) != 0 {
		return Command{}, ErrMalformed
	}

	flags := read32(input[16:])
	command := Command{
		CreditCharge: read16(input[4:]),
		Status:       read32(input[8:]),
		Command:      read16(input[12:]),
		Credits:      read16(input[14:]),
		Flags:        flags,
		MessageID:    read64(input[24:]),
		TreeID:       read32(input[36:]),
		SessionID:    read64(input[40:]),
		Direction:    DirectionRequest,
		Payload:      input[HeaderSize:],
	}

	if flags&FlagAsyncCommand != 0 {
		command.AsyncID = read32(input[32:])
	} else {
		command.ChannelSequence = read16(input[32:])
		command.TreeID = read32(input[36:])
	}

	if err := decodePayload(&command, command.Payload); err != nil {
		return Command{}, err
	}
	return command, nil
}

func decodePayload(command *Command, payload []byte) error {
	if len(payload) < 2 {
		return nil
	}
	structureSize := read16(payload[:2])
	switch command.Command {
	case CommandNegotiate:
		switch structureSize {
		case 36:
			request, err := decodeNegotiateRequest(payload)
			if err != nil {
				return err
			}
			command.Direction = DirectionRequest
			command.NegotiateRequest = request
		case 65:
			response, err := decodeNegotiateResponse(payload)
			if err != nil {
				return err
			}
			command.Direction = DirectionResponse
			command.NegotiateResponse = response
		}
	case CommandSessionSetup:
		switch structureSize {
		case 25:
			request, err := decodeSessionSetupRequest(payload)
			if err != nil {
				return err
			}
			command.Direction = DirectionRequest
			command.SessionRequest = request
		case 9:
			response, err := decodeSessionSetupResponse(payload)
			if err != nil {
				return err
			}
			command.Direction = DirectionResponse
			command.SessionResponse = response
		}
	case CommandCreate:
		switch structureSize {
		case 57:
			request, err := decodeCreateRequest(payload)
			if err != nil {
				return err
			}
			command.Direction = DirectionRequest
			command.CreateRequest = request
		case 89:
			response, err := decodeCreateResponse(payload)
			if err != nil {
				return err
			}
			command.Direction = DirectionResponse
			command.CreateResponse = response
		}
	}
	return nil
}

func MarshalFrame(frame Frame, buf []byte) ([]byte, error) {
	if len(frame.Commands) == 0 {
		return nil, ErrInvalidCommand
	}

	total := uint64(0)
	payloadSizes := make([]int, len(frame.Commands))
	for index := range frame.Commands {
		size, err := marshalCommandSize(&frame.Commands[index])
		if err != nil {
			return nil, err
		}
		payloadSizes[index] = size
		total += uint64(HeaderSize + size)
		if index != len(frame.Commands)-1 {
			padding := padBytes(HeaderSize+size, ContextAlignment)
			total += uint64(padding)
		}
		if total > uint64(maxInt) {
			return nil, ErrLengthOverflow
		}
	}

	need := int(total)
	if cap(buf) < need {
		buf = make([]byte, 0, need)
	} else {
		buf = buf[:0]
	}

	for index := range frame.Commands {
		oldLength := len(buf)
		payloadSize := payloadSizes[index]
		paddedPayload := payloadSize
		if index != len(frame.Commands)-1 {
			paddedPayload += padBytes(HeaderSize+payloadSize, ContextAlignment)
		}

		buf = buf[:oldLength+HeaderSize+paddedPayload]
		header := buf[oldLength : oldLength+HeaderSize]
		putProtocolID(header)
		put16(header[6:], HeaderSize)
		command := &frame.Commands[index]
		put16(header[4:], command.CreditCharge)
		put32(header[8:], command.Status)
		put16(header[12:], command.Command)
		put16(header[14:], command.Credits)
		put32(header[16:], command.Flags)
		if index != len(frame.Commands)-1 {
			put32(header[20:], uint32(HeaderSize+paddedPayload))
		}
		put64(header[24:], command.MessageID)
		if command.Flags&FlagAsyncCommand != 0 {
			put32(header[32:], command.AsyncID)
		} else {
			put16(header[32:], command.ChannelSequence)
		}
		put32(header[36:], command.TreeID)
		put64(header[40:], command.SessionID)

		payload := buf[oldLength+HeaderSize : oldLength+HeaderSize+payloadSize]
		if err := marshalCommandPayload(command, payload); err != nil {
			return nil, err
		}
	}

	return buf, nil
}

func marshalCommandSize(command *Command) (int, error) {
	switch command.Command {
	case CommandNegotiate:
		switch command.Direction {
		case DirectionRequest:
			if command.NegotiateRequest != nil {
				return negotiateRequestSize(command.NegotiateRequest)
			}
		case DirectionResponse:
			if command.NegotiateResponse != nil {
				return negotiateResponseSize(command.NegotiateResponse)
			}
		default:
			return 0, ErrInvalidDirection
		}
	case CommandSessionSetup:
		switch command.Direction {
		case DirectionRequest:
			if command.SessionRequest != nil {
				return sessionSetupRequestSize(command.SessionRequest), nil
			}
		case DirectionResponse:
			if command.SessionResponse != nil {
				return sessionSetupResponseSize(command.SessionResponse), nil
			}
		default:
			return 0, ErrInvalidDirection
		}
	case CommandCreate:
		switch command.Direction {
		case DirectionRequest:
			if command.CreateRequest != nil {
				return createRequestSize(command.CreateRequest)
			}
		case DirectionResponse:
			if command.CreateResponse != nil {
				return createResponseSize(command.CreateResponse)
			}
		default:
			return 0, ErrInvalidDirection
		}
	}
	if uint64(len(command.Payload)) > uint64(maxInt) {
		return 0, ErrLengthOverflow
	}
	return len(command.Payload), nil
}

func marshalCommandPayload(command *Command, payload []byte) error {
	switch command.Command {
	case CommandNegotiate:
		switch command.Direction {
		case DirectionRequest:
			if command.NegotiateRequest != nil {
				return marshalNegotiateRequest(command.NegotiateRequest, payload)
			}
		case DirectionResponse:
			if command.NegotiateResponse != nil {
				return marshalNegotiateResponse(command.NegotiateResponse, payload)
			}
		default:
			return ErrInvalidDirection
		}
	case CommandSessionSetup:
		switch command.Direction {
		case DirectionRequest:
			if command.SessionRequest != nil {
				return marshalSessionSetupRequest(command.SessionRequest, payload)
			}
		case DirectionResponse:
			if command.SessionResponse != nil {
				return marshalSessionSetupResponse(command.SessionResponse, payload)
			}
		default:
			return ErrInvalidDirection
		}
	case CommandCreate:
		switch command.Direction {
		case DirectionRequest:
			if command.CreateRequest != nil {
				return marshalCreateRequest(command.CreateRequest, payload)
			}
		case DirectionResponse:
			if command.CreateResponse != nil {
				return marshalCreateResponse(command.CreateResponse, payload)
			}
		default:
			return ErrInvalidDirection
		}
	}
	copy(payload, command.Payload)
	return nil
}

const maxInt = int(^uint(0) >> 1)
