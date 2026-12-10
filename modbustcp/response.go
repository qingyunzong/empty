package modbustcp

import "encoding/binary"

func MarshalResponse(response any) ([]byte, error) {
	switch r := response.(type) {
	case ExceptionResponse:
		return marshalException(r)
	case *ExceptionResponse:
		return marshalException(*r)
	case ReadBitsResponse:
		return marshalReadBitsResponse(r)
	case ReadRegistersResponse:
		return marshalReadRegistersResponse(r)
	case WriteSingleCoilResponse:
		return marshalWriteSingleCoil(r)
	case WriteSingleRegisterResponse:
		return marshalWriteSingleRegister(r)
	case ReadExceptionStatusResponse:
		return []byte{FunctionReadExceptionStatus, r.Status}, nil
	case DiagnosticsResponse:
		return marshalDiagnostics(r)
	case GetCommEventCounterResponse:
		pdu := make([]byte, 5)
		pdu[0] = FunctionGetCommEventCounter
		binary.BigEndian.PutUint16(pdu[1:], r.Status)
		binary.BigEndian.PutUint16(pdu[3:], r.EventCount)
		return pdu, nil
	case GetCommEventLogResponse:
		if len(r.Events) > 64 {
			return nil, ErrPDULength
		}
		pdu := make([]byte, 8, 8+len(r.Events))
		pdu[0] = FunctionGetCommEventLog
		pdu[1] = byte(7 + len(r.Events))
		binary.BigEndian.PutUint16(pdu[2:], r.Status)
		binary.BigEndian.PutUint16(pdu[4:], r.EventCount)
		binary.BigEndian.PutUint16(pdu[6:], r.MessageCount)
		return append(pdu, r.Events...), nil
	case WriteMultipleCoilsResponse:
		if r.Quantity == 0 || r.Quantity > maxWriteMultipleCoils {
			return nil, ErrQuantity
		}
		pdu := make([]byte, 5)
		pdu[0] = FunctionWriteMultipleCoils
		binary.BigEndian.PutUint16(pdu[1:], r.Address)
		binary.BigEndian.PutUint16(pdu[3:], r.Quantity)
		return pdu, nil
	case WriteMultipleRegistersResponse:
		if r.Quantity == 0 {
			return nil, ErrQuantity
		}
		pdu := make([]byte, 5)
		pdu[0] = FunctionWriteMultipleRegisters
		binary.BigEndian.PutUint16(pdu[1:], r.Address)
		binary.BigEndian.PutUint16(pdu[3:], r.Quantity)
		return pdu, nil
	case ReportServerIDResponse:
		if len(r.AdditionalData) > PDUMaxLength-3 {
			return nil, ErrPDULength
		}
		pdu := make([]byte, 3, 3+len(r.AdditionalData))
		pdu[0] = FunctionReportServerID
		pdu[1] = r.ServerID
		if r.Running {
			pdu[2] = 0x03
		}
		return append(pdu, r.AdditionalData...), nil
	case ReadFileRecordResponse:
		return marshalReadFileRecordResponse(r)
	case WriteFileRecordResponse:
		return marshalWriteFileRecord(r)
	case MaskWriteRegisterResponse:
		return marshalMaskWriteRegister(r)
	case ReadFIFOQueueResponse:
		return marshalReadFIFOQueueResponse(r)
	case EncapsulatedInterfaceResponse:
		return marshalEncapsulatedInterface(r)
	default:
		return nil, ErrUnknownFunctionCode
	}
}

func marshalReadBitsResponse(r ReadBitsResponse) ([]byte, error) {
	if len(r.Values) == 0 || len(r.Values) > maxBitsQuantity {
		return nil, ErrQuantity
	}
	data := boolsToBytes(r.Values)
	function := r.FunctionCode
	if function == 0 {
		function = FunctionReadCoils
	}
	return append([]byte{function, byte(len(data))}, data...), nil
}

func marshalReadRegistersResponse(r ReadRegistersResponse) ([]byte, error) {
	if len(r.Values) == 0 || len(r.Values) > maxRegistersQuantity {
		return nil, ErrQuantity
	}
	data := registersToBytes(r.Values)
	function := r.FunctionCode
	if function == 0 {
		function = FunctionReadHoldingRegisters
	}
	return append([]byte{function, byte(len(data))}, data...), nil
}

func marshalException(r ExceptionResponse) ([]byte, error) {
	if r.FunctionCode == 0 || r.FunctionCode > 0x7f || r.ExceptionCode == 0 {
		return nil, ErrExceptionCode
	}
	return []byte{r.FunctionCode | 0x80, r.ExceptionCode}, nil
}

func marshalReadFileRecordResponse(r ReadFileRecordResponse) ([]byte, error) {
	if len(r.Records) == 0 {
		return nil, ErrFileRecord
	}
	dataLength := 1
	for _, record := range r.Records {
		if int(record.RecordLength) != len(record.Data)/2 || len(record.Data)%2 != 0 {
			return nil, ErrFileRecord
		}
		dataLength += 2 + len(record.Data)
	}
	if dataLength > PDUMaxLength {
		return nil, ErrPDULength
	}

	out := make([]byte, 2, dataLength)
	out[0] = FunctionReadFileRecord
	out[1] = byte(dataLength - 1)
	for _, record := range r.Records {
		out = append(out, record.RecordLength, byte(len(record.Data)))
		out = append(out, record.Data...)
	}
	return out, nil
}

func marshalReadFIFOQueueResponse(r ReadFIFOQueueResponse) ([]byte, error) {
	if int(r.FIFOCount) != len(r.Values) || r.FIFOCount > maxFIFOValues {
		return nil, ErrQuantity
	}
	pdu := []byte{FunctionReadFIFOQueue}
	pdu = appendUint16(pdu, uint16(2+len(r.Values)*2))
	pdu = appendUint16(pdu, r.FIFOCount)
	for _, value := range r.Values {
		pdu = appendUint16(pdu, value)
	}
	return pdu, nil
}
