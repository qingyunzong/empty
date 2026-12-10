package modbustcp

func UnmarshalPDU(pdu []byte, direction Direction) (any, error) {
	if len(pdu) < 1 || len(pdu) > PDUMaxLength {
		return nil, ErrPDULength
	}
	if pdu[0]&0x80 != 0 {
		if direction != Response || len(pdu) != 2 || pdu[0] == 0x80 || pdu[1] == 0 {
			return nil, ErrExceptionCode
		}
		return ExceptionResponse{FunctionCode: pdu[0] &^ 0x80, ExceptionCode: pdu[1]}, nil
	}

	function := pdu[0]
	data := pdu[1:]
	switch direction {
	case Request:
		return unmarshalRequest(function, data)
	case Response:
		return unmarshalResponse(function, data)
	default:
		return nil, ErrDirection
	}
}

func unmarshalRequest(function uint8, data []byte) (any, error) {
	switch function {
	case FunctionReadCoils:
		return unmarshalReadBitRequest(function, data)
	case FunctionReadDiscreteInputs:
		return unmarshalReadBitRequest(function, data)
	case FunctionReadHoldingRegisters:
		return unmarshalReadRegisterRequest(function, data)
	case FunctionReadInputRegisters:
		return unmarshalReadRegisterRequest(function, data)
	case FunctionWriteSingleCoil:
		if len(data) != 4 {
			return nil, ErrPDULength
		}
		value := readUint16(data[2:])
		if value != 0 && value != 0xff00 {
			return nil, ErrValue
		}
		return WriteSingleCoilRequest{Address: readUint16(data[:2]), On: value == 0xff00}, nil
	case FunctionWriteSingleRegister:
		if len(data) != 4 {
			return nil, ErrPDULength
		}
		return WriteSingleRegisterRequest{Address: readUint16(data[:2]), Value: readUint16(data[2:])}, nil
	case FunctionReadExceptionStatus:
		if len(data) != 0 {
			return nil, ErrPDULength
		}
		return ReadExceptionStatusRequest{}, nil
	case FunctionDiagnostics:
		return unmarshalDiagnostics(data)
	case FunctionGetCommEventCounter:
		if len(data) != 0 {
			return nil, ErrPDULength
		}
		return GetCommEventCounterRequest{}, nil
	case FunctionGetCommEventLog:
		if len(data) != 0 {
			return nil, ErrPDULength
		}
		return GetCommEventLogRequest{}, nil
	case FunctionWriteMultipleCoils:
		return unmarshalWriteMultipleCoilsRequest(data)
	case FunctionWriteMultipleRegisters:
		return unmarshalWriteMultipleRegistersRequest(data)
	case FunctionReportServerID:
		if len(data) != 0 {
			return nil, ErrPDULength
		}
		return ReportServerIDRequest{}, nil
	case FunctionReadFileRecord:
		return unmarshalReadFileRecordRequest(data)
	case FunctionWriteFileRecord:
		return unmarshalWriteFileRecordRequest(data)
	case FunctionMaskWriteRegister:
		if len(data) != 6 {
			return nil, ErrPDULength
		}
		return MaskWriteRegisterRequest{
			Address: readUint16(data),
			AndMask: readUint16(data[2:]),
			OrMask:  readUint16(data[4:]),
		}, nil
	case FunctionReadWriteMultipleRegisters:
		return unmarshalReadWriteMultipleRegistersRequest(data)
	case FunctionReadFIFOQueue:
		if len(data) != 2 {
			return nil, ErrPDULength
		}
		return ReadFIFOQueueRequest{Address: readUint16(data)}, nil
	case FunctionEncapsulatedInterface:
		if len(data) < 1 {
			return nil, ErrPDULength
		}
		return EncapsulatedInterfaceRequest{MEIType: data[0], Data: cloneBytes(data[1:])}, nil
	default:
		return RawPDU{FunctionCode: function, Data: cloneBytes(data)}, nil
	}
}

func unmarshalReadBitRequest(function uint8, data []byte) (any, error) {
	if len(data) != 4 {
		return nil, ErrPDULength
	}
	request := ReadCoilsRequest{Address: readUint16(data), Quantity: readUint16(data[2:])}
	if err := checkAddressQuantity(request.Address, request.Quantity, maxBitsQuantity); err != nil {
		return nil, err
	}
	if function == FunctionReadDiscreteInputs {
		return ReadDiscreteInputsRequest(request), nil
	}
	return request, nil
}

func unmarshalReadRegisterRequest(function uint8, data []byte) (any, error) {
	if len(data) != 4 {
		return nil, ErrPDULength
	}
	request := ReadHoldingRegistersRequest{Address: readUint16(data), Quantity: readUint16(data[2:])}
	if err := checkAddressQuantity(request.Address, request.Quantity, maxRegistersQuantity); err != nil {
		return nil, err
	}
	if function == FunctionReadInputRegisters {
		return ReadInputRegistersRequest(request), nil
	}
	return request, nil
}

func unmarshalDiagnostics(data []byte) (any, error) {
	if len(data) < 2 {
		return nil, ErrPDULength
	}
	subFunction := readUint16(data)
	payload := cloneBytes(data[2:])
	expected, known := diagnosticsDataLength(subFunction)
	if known && len(payload) != expected {
		return nil, ErrPDULength
	}
	return DiagnosticsRequest{SubFunction: subFunction, Data: payload}, nil
}

func diagnosticsDataLength(subFunction uint16) (int, bool) {
	switch subFunction {
	case 0x0000, 0x0002, 0x0003, 0x0004, 0x000A, 0x000B,
		0x0010, 0x0011, 0x0012, 0x0014, 0x0015, 0x0016, 0x0017:
		return 2, true
	case 0x0001, 0x0005, 0x0006, 0x0007, 0x0008, 0x0009, 0x000C, 0x000D, 0x000E:
		return 0, true
	default:
		return 0, false
	}
}

func unmarshalWriteMultipleCoilsRequest(data []byte) (any, error) {
	if len(data) < 5 {
		return nil, ErrPDULength
	}
	address := readUint16(data)
	quantity := readUint16(data[2:])
	byteCount := int(data[4])
	if err := checkAddressQuantity(address, quantity, maxWriteMultipleCoils); err != nil {
		return nil, err
	}
	if byteCount != (int(quantity)+7)/8 || len(data[5:]) != byteCount {
		return nil, ErrByteCount
	}
	packed := data[5:]
	if unused := 8 - (int(quantity) % 8); unused != 8 {
		if packed[len(packed)-1]&(0xff<<(8-unused)) != 0 {
			return nil, ErrValue
		}
	}
	return WriteMultipleCoilsRequest{Address: address, Values: bytesToBools(data[5:], int(quantity))}, nil
}

func unmarshalWriteMultipleRegistersRequest(data []byte) (any, error) {
	if len(data) < 5 {
		return nil, ErrPDULength
	}
	address := readUint16(data)
	quantity := readUint16(data[2:])
	byteCount := int(data[4])
	if err := checkAddressQuantity(address, quantity, maxWriteMultipleRegisters); err != nil {
		return nil, err
	}
	if byteCount != int(quantity)*2 || len(data[5:]) != byteCount {
		return nil, ErrByteCount
	}
	values, err := bytesToRegisters(data[5:])
	if err != nil {
		return nil, err
	}
	return WriteMultipleRegistersRequest{Address: address, Values: values}, nil
}

func unmarshalReadFileRecordRequest(data []byte) (any, error) {
	if len(data) < 1 || int(data[0]) != len(data)-1 || len(data)%7 != 1 {
		return nil, ErrFileRecord
	}
	records := make([]FileReadRequest, 0, len(data)/7)
	for offset := 1; offset+7 <= len(data); offset += 7 {
		record := FileReadRequest{
			ReferenceType: data[offset],
			FileNumber:    readUint16(data[offset+1:]),
			RecordNumber:  readUint16(data[offset+3:]),
			RecordLength:  readUint16(data[offset+5:]),
		}
		if record.ReferenceType != 6 || record.RecordLength == 0 || record.RecordLength > maxFileRecordReadLength {
			return nil, ErrFileRecord
		}
		records = append(records, record)
	}
	return ReadFileRecordRequest{Records: records}, nil
}

func unmarshalWriteFileRecordRequest(data []byte) (any, error) {
	if len(data) < 1 || int(data[0]) != len(data)-1 {
		return nil, ErrFileRecord
	}
	records := make([]FileWriteRecord, 0)
	for offset := 1; offset < len(data); {
		if len(data)-offset < 7 {
			return nil, ErrFileRecord
		}
		recordLength := readUint16(data[offset+5:])
		if recordLength == 0 || recordLength > PDUMaxLength/2 {
			return nil, ErrFileRecord
		}
		if data[offset] != 6 {
			return nil, ErrFileRecord
		}
		recordSize := 7 + int(recordLength)*2
		if offset+recordSize > len(data) {
			return nil, ErrFileRecord
		}
		records = append(records, FileWriteRecord{
			ReferenceType: data[offset],
			FileNumber:    readUint16(data[offset+1:]),
			RecordNumber:  readUint16(data[offset+3:]),
			RecordLength:  recordLength,
			Data:          cloneBytes(data[offset+7 : offset+recordSize]),
		})
		offset += recordSize
	}
	return WriteFileRecordRequest{Records: records}, nil
}

func unmarshalReadWriteMultipleRegistersRequest(data []byte) (any, error) {
	if len(data) < 9 {
		return nil, ErrPDULength
	}
	readAddress := readUint16(data)
	readQuantity := readUint16(data[2:])
	writeAddress := readUint16(data[4:])
	writeQuantity := readUint16(data[6:])
	byteCount := int(data[8])
	if err := checkAddressQuantity(readAddress, readQuantity, maxRegistersQuantity); err != nil {
		return nil, err
	}
	if err := checkAddressQuantity(writeAddress, writeQuantity, maxReadWriteWriteRegisters); err != nil {
		return nil, err
	}
	if byteCount != int(writeQuantity)*2 || len(data[9:]) != byteCount {
		return nil, ErrByteCount
	}
	values, err := bytesToRegisters(data[9:])
	if err != nil {
		return nil, err
	}
	return ReadWriteMultipleRegistersRequest{
		ReadAddress:  readAddress,
		ReadQuantity: readQuantity,
		WriteAddress: writeAddress,
		Values:       values,
	}, nil
}
