package modbustcp

func unmarshalResponse(function uint8, data []byte) (any, error) {
	switch function {
	case FunctionReadCoils, FunctionReadDiscreteInputs:
		if len(data) < 1 || int(data[0]) != len(data)-1 {
			return nil, ErrByteCount
		}
		if data[0] == 0 || data[0] > 250 {
			return nil, ErrQuantity
		}
		return ReadBitsResponse{FunctionCode: function, Values: bytesToBools(data[1:], int(data[0])*8)}, nil

	case FunctionReadHoldingRegisters, FunctionReadInputRegisters, FunctionReadWriteMultipleRegisters:
		if len(data) < 1 || int(data[0]) != len(data)-1 || data[0] == 0 || data[0]%2 != 0 {
			return nil, ErrByteCount
		}
		if data[0] > maxRegistersQuantity*2 {
			return nil, ErrQuantity
		}
		values, err := bytesToRegisters(data[1:])
		if err != nil {
			return nil, err
		}
		return ReadRegistersResponse{FunctionCode: function, Values: values}, nil

	case FunctionWriteSingleCoil:
		if len(data) != 4 {
			return nil, ErrPDULength
		}
		value := readUint16(data[2:])
		if value != 0 && value != 0xff00 {
			return nil, ErrValue
		}
		return WriteSingleCoilResponse{Address: readUint16(data), On: value == 0xff00}, nil

	case FunctionWriteSingleRegister:
		if len(data) != 4 {
			return nil, ErrPDULength
		}
		return WriteSingleRegisterResponse{Address: readUint16(data), Value: readUint16(data[2:])}, nil

	case FunctionReadExceptionStatus:
		if len(data) != 1 {
			return nil, ErrPDULength
		}
		return ReadExceptionStatusResponse{Status: data[0]}, nil

	case FunctionDiagnostics:
		return unmarshalDiagnostics(data)

	case FunctionGetCommEventCounter:
		if len(data) != 4 {
			return nil, ErrPDULength
		}
		return GetCommEventCounterResponse{Status: readUint16(data), EventCount: readUint16(data[2:])}, nil

	case FunctionGetCommEventLog:
		if len(data) < 7 || int(data[0]) != len(data) || data[0] < 7 || data[0] > 71 {
			return nil, ErrByteCount
		}
		return GetCommEventLogResponse{
			Status:       readUint16(data[1:]),
			EventCount:   readUint16(data[3:]),
			MessageCount: readUint16(data[5:]),
			Events:       cloneBytes(data[7:]),
		}, nil

	case FunctionWriteMultipleCoils:
		if len(data) != 4 {
			return nil, ErrPDULength
		}
		return WriteMultipleCoilsResponse{Address: readUint16(data), Quantity: readUint16(data[2:])}, nil

	case FunctionWriteMultipleRegisters:
		if len(data) != 4 {
			return nil, ErrPDULength
		}
		return WriteMultipleRegistersResponse{Address: readUint16(data), Quantity: readUint16(data[2:])}, nil

	case FunctionReportServerID:
		if len(data) < 2 {
			return nil, ErrPDULength
		}
		if data[1] != 0x00 && data[1] != 0x03 {
			return nil, ErrValue
		}
		return ReportServerIDResponse{
			ServerID:       data[0],
			Running:        data[1] == 0x03,
			AdditionalData: cloneBytes(data[2:]),
		}, nil

	case FunctionReadFileRecord:
		return unmarshalReadFileRecordResponse(data)

	case FunctionWriteFileRecord:
		request, err := unmarshalWriteFileRecordRequest(data)
		if err != nil {
			return nil, err
		}
		return request, nil

	case FunctionMaskWriteRegister:
		if len(data) != 6 {
			return nil, ErrPDULength
		}
		return MaskWriteRegisterResponse{
			Address: readUint16(data),
			AndMask: readUint16(data[2:]),
			OrMask:  readUint16(data[4:]),
		}, nil

	case FunctionReadFIFOQueue:
		return unmarshalReadFIFOQueueResponse(data)

	case FunctionEncapsulatedInterface:
		if len(data) < 1 {
			return nil, ErrPDULength
		}
		return EncapsulatedInterfaceResponse{MEIType: data[0], Data: cloneBytes(data[1:])}, nil

	default:
		return RawPDU{FunctionCode: function, Data: cloneBytes(data)}, nil
	}
}

func unmarshalReadFileRecordResponse(data []byte) (any, error) {
	if len(data) < 1 || int(data[0]) != len(data)-1 {
		return nil, ErrFileRecord
	}
	records := make([]FileReadResponse, 0)
	for offset := 1; offset < len(data); {
		if len(data)-offset < 2 {
			return nil, ErrFileRecord
		}
		recordLength := int(data[offset])
		byteLength := int(data[offset+1])
		if recordLength == 0 || byteLength != recordLength*2 || offset+2+byteLength > len(data) {
			return nil, ErrFileRecord
		}
		records = append(records, FileReadResponse{
			RecordLength: data[offset],
			Data:         cloneBytes(data[offset+2 : offset+2+byteLength]),
		})
		offset += 2 + byteLength
	}
	return ReadFileRecordResponse{Records: records}, nil
}

func unmarshalReadFIFOQueueResponse(data []byte) (any, error) {
	if len(data) < 4 {
		return nil, ErrPDULength
	}
	byteCount := int(readUint16(data))
	fifoCount := int(readUint16(data[2:]))
	if byteCount != len(data)-2 || byteCount != fifoCount*2+2 || byteCount > maxFIFOValues*2+2 {
		return nil, ErrByteCount
	}
	if fifoCount > maxFIFOValues || len(data[4:]) != fifoCount*2 {
		return nil, ErrQuantity
	}
	values, err := bytesToRegisters(data[4:])
	if err != nil {
		return nil, err
	}
	return ReadFIFOQueueResponse{FIFOCount: uint16(fifoCount), Values: values}, nil
}
