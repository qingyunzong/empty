package modbustcp

import "encoding/binary"

const (
	maxBitsQuantity            = 2000
	maxRegistersQuantity       = 125
	maxWriteMultipleCoils      = 1968
	maxWriteMultipleRegisters  = 123
	maxReadWriteWriteRegisters = 121
	maxFileRecordReadLength    = 120
	maxFileRecordWrites        = 120
	maxFIFOValues              = 31
)

func appendUint16(dst []byte, value uint16) []byte {
	var buf [2]byte
	binary.BigEndian.PutUint16(buf[:], value)
	return append(dst, buf[:]...)
}

func readUint16(b []byte) uint16 {
	return binary.BigEndian.Uint16(b)
}

func cloneBytes(b []byte) []byte {
	if len(b) == 0 {
		return nil
	}
	out := make([]byte, len(b))
	copy(out, b)
	return out
}

func boolsToBytes(values []bool) []byte {
	if len(values) == 0 {
		return nil
	}
	out := make([]byte, (len(values)+7)/8)
	for i, value := range values {
		if value {
			out[i/8] |= 1 << uint(i%8)
		}
	}
	return out
}

func bytesToBools(data []byte, quantity int) []bool {
	out := make([]bool, quantity)
	for i := range out {
		out[i] = data[i/8]&(1<<uint(i%8)) != 0
	}
	return out
}

func registersToBytes(values []uint16) []byte {
	if len(values) == 0 {
		return nil
	}
	out := make([]byte, len(values)*2)
	for i, value := range values {
		binary.BigEndian.PutUint16(out[i*2:], value)
	}
	return out
}

func bytesToRegisters(data []byte) ([]uint16, error) {
	if len(data)%2 != 0 {
		return nil, ErrByteCount
	}
	out := make([]uint16, len(data)/2)
	for i := range out {
		out[i] = readUint16(data[i*2:])
	}
	return out, nil
}

func checkAddressQuantity(address, quantity uint16, maxQuantity uint16) error {
	if quantity == 0 || quantity > maxQuantity {
		return ErrQuantity
	}
	if uint32(address)+uint32(quantity)-1 > 0xffff {
		return ErrAddress
	}
	return nil
}

func MarshalRequest(request any) ([]byte, error) {
	switch r := request.(type) {
	case RawPDU:
		return marshalRawPDU(r)
	case *RawPDU:
		return marshalRawPDU(*r)
	case ReadCoilsRequest:
		return marshalReadBitRequest(FunctionReadCoils, r.Address, r.Quantity)
	case ReadDiscreteInputsRequest:
		return marshalReadBitRequest(FunctionReadDiscreteInputs, r.Address, r.Quantity)
	case ReadHoldingRegistersRequest:
		return marshalReadRegisterRequest(FunctionReadHoldingRegisters, r.Address, r.Quantity)
	case ReadInputRegistersRequest:
		return marshalReadRegisterRequest(FunctionReadInputRegisters, r.Address, r.Quantity)
	case WriteSingleCoilRequest:
		return marshalWriteSingleCoil(r)
	case WriteSingleRegisterRequest:
		return marshalWriteSingleRegister(r)
	case ReadExceptionStatusRequest:
		return []byte{FunctionReadExceptionStatus}, nil
	case DiagnosticsRequest:
		return marshalDiagnostics(r)
	case GetCommEventCounterRequest:
		return []byte{FunctionGetCommEventCounter}, nil
	case GetCommEventLogRequest:
		return []byte{FunctionGetCommEventLog}, nil
	case WriteMultipleCoilsRequest:
		return marshalWriteMultipleCoils(r)
	case WriteMultipleRegistersRequest:
		return marshalWriteMultipleRegisters(r)
	case ReportServerIDRequest:
		return []byte{FunctionReportServerID}, nil
	case ReadFileRecordRequest:
		return marshalReadFileRecord(r)
	case WriteFileRecordRequest:
		return marshalWriteFileRecord(r)
	case MaskWriteRegisterRequest:
		return marshalMaskWriteRegister(r)
	case ReadWriteMultipleRegistersRequest:
		return marshalReadWriteMultipleRegisters(r)
	case ReadFIFOQueueRequest:
		pdu := []byte{FunctionReadFIFOQueue, 0, 0}
		binary.BigEndian.PutUint16(pdu[1:], r.Address)
		return pdu, nil
	case EncapsulatedInterfaceRequest:
		return marshalEncapsulatedInterface(r)
	default:
		return nil, ErrUnknownFunctionCode
	}
}

func marshalRawPDU(pdu RawPDU) ([]byte, error) {
	if pdu.FunctionCode == 0 || int(pdu.FunctionCode) > 0x7f {
		return nil, ErrValue
	}
	out := make([]byte, 1+len(pdu.Data))
	out[0] = pdu.FunctionCode
	copy(out[1:], pdu.Data)
	return out, nil
}

func marshalReadBitRequest(function uint8, address, quantity uint16) ([]byte, error) {
	if err := checkAddressQuantity(address, quantity, maxBitsQuantity); err != nil {
		return nil, err
	}
	return []byte{function, byte(address >> 8), byte(address), byte(quantity >> 8), byte(quantity)}, nil
}

func marshalReadRegisterRequest(function uint8, address, quantity uint16) ([]byte, error) {
	if err := checkAddressQuantity(address, quantity, maxRegistersQuantity); err != nil {
		return nil, err
	}
	return []byte{function, byte(address >> 8), byte(address), byte(quantity >> 8), byte(quantity)}, nil
}

func marshalWriteSingleCoil(r WriteSingleCoilRequest) ([]byte, error) {
	value := uint16(0)
	if r.On {
		value = 0xff00
	}
	return []byte{FunctionWriteSingleCoil, byte(r.Address >> 8), byte(r.Address), byte(value >> 8), byte(value)}, nil
}

func marshalWriteSingleRegister(r WriteSingleRegisterRequest) ([]byte, error) {
	pdu := make([]byte, 5)
	pdu[0] = FunctionWriteSingleRegister
	binary.BigEndian.PutUint16(pdu[1:], r.Address)
	binary.BigEndian.PutUint16(pdu[3:], r.Value)
	return pdu, nil
}

func marshalDiagnostics(r DiagnosticsRequest) ([]byte, error) {
	if len(r.Data) > PDUMaxLength-3 {
		return nil, ErrPDULength
	}
	out := make([]byte, 3, 3+len(r.Data))
	out[0] = FunctionDiagnostics
	binary.BigEndian.PutUint16(out[1:], r.SubFunction)
	return append(out, r.Data...), nil
}

func marshalWriteMultipleCoils(r WriteMultipleCoilsRequest) ([]byte, error) {
	if len(r.Values) > maxWriteMultipleCoils {
		return nil, ErrQuantity
	}
	if err := checkAddressQuantity(r.Address, uint16(len(r.Values)), maxWriteMultipleCoils); err != nil {
		return nil, err
	}
	quantity := uint16(len(r.Values))
	byteCount := (len(r.Values) + 7) / 8
	out := make([]byte, 6, 6+byteCount)
	out[0] = FunctionWriteMultipleCoils
	binary.BigEndian.PutUint16(out[1:], r.Address)
	binary.BigEndian.PutUint16(out[3:], quantity)
	out[5] = byte(byteCount)
	return append(out, boolsToBytes(r.Values)...), nil
}

func marshalWriteMultipleRegisters(r WriteMultipleRegistersRequest) ([]byte, error) {
	if len(r.Values) > maxWriteMultipleRegisters {
		return nil, ErrQuantity
	}
	if err := checkAddressQuantity(r.Address, uint16(len(r.Values)), maxWriteMultipleRegisters); err != nil {
		return nil, err
	}
	quantity := uint16(len(r.Values))
	byteCount := len(r.Values) * 2
	out := make([]byte, 6, 6+byteCount)
	out[0] = FunctionWriteMultipleRegisters
	binary.BigEndian.PutUint16(out[1:], r.Address)
	binary.BigEndian.PutUint16(out[3:], quantity)
	out[5] = byte(byteCount)
	return append(out, registersToBytes(r.Values)...), nil
}

func marshalReadFileRecord(r ReadFileRecordRequest) ([]byte, error) {
	if len(r.Records) == 0 || len(r.Records) > 35 {
		return nil, ErrFileRecord
	}
	if 1+len(r.Records)*7 > PDUMaxLength {
		return nil, ErrPDULength
	}
	out := []byte{FunctionReadFileRecord, byte(len(r.Records) * 7)}
	for _, record := range r.Records {
		if record.ReferenceType != 6 || record.RecordLength == 0 || record.RecordLength > maxFileRecordReadLength {
			return nil, ErrFileRecord
		}
		out = append(out, record.ReferenceType)
		out = appendUint16(out, record.FileNumber)
		out = appendUint16(out, record.RecordNumber)
		out = appendUint16(out, record.RecordLength)
	}
	return out, nil
}

func marshalWriteFileRecord(r WriteFileRecordRequest) ([]byte, error) {
	if len(r.Records) == 0 {
		return nil, ErrFileRecord
	}
	out := []byte{FunctionWriteFileRecord}
	dataLength := 0
	for _, record := range r.Records {
		if record.ReferenceType != 6 || record.RecordLength == 0 ||
			record.RecordLength > PDUMaxLength/2 || len(record.Data) != int(record.RecordLength)*2 {
			return nil, ErrFileRecord
		}
		dataLength += 7 + len(record.Data)
	}
	if dataLength > PDUMaxLength-1 || dataLength > maxFileRecordWrites {
		return nil, ErrFileRecord
	}
	out = append(out, byte(dataLength))
	for _, record := range r.Records {
		out = append(out, record.ReferenceType)
		out = appendUint16(out, record.FileNumber)
		out = appendUint16(out, record.RecordNumber)
		out = appendUint16(out, record.RecordLength)
		out = append(out, record.Data...)
	}
	return out, nil
}

func marshalMaskWriteRegister(r MaskWriteRegisterRequest) ([]byte, error) {
	pdu := make([]byte, 7)
	pdu[0] = FunctionMaskWriteRegister
	binary.BigEndian.PutUint16(pdu[1:], r.Address)
	binary.BigEndian.PutUint16(pdu[3:], r.AndMask)
	binary.BigEndian.PutUint16(pdu[5:], r.OrMask)
	return pdu, nil
}

func marshalReadWriteMultipleRegisters(r ReadWriteMultipleRegistersRequest) ([]byte, error) {
	if err := checkAddressQuantity(r.ReadAddress, r.ReadQuantity, maxRegistersQuantity); err != nil {
		return nil, err
	}
	if err := checkAddressQuantity(r.WriteAddress, uint16(len(r.Values)), maxReadWriteWriteRegisters); err != nil {
		return nil, err
	}
	if len(r.Values)*2 > PDUMaxLength-10 {
		return nil, ErrPDULength
	}
	pdu := make([]byte, 10, 10+len(r.Values)*2)
	pdu[0] = FunctionReadWriteMultipleRegisters
	binary.BigEndian.PutUint16(pdu[1:], r.ReadAddress)
	binary.BigEndian.PutUint16(pdu[3:], r.ReadQuantity)
	binary.BigEndian.PutUint16(pdu[5:], r.WriteAddress)
	binary.BigEndian.PutUint16(pdu[7:], uint16(len(r.Values)))
	pdu[9] = byte(len(r.Values) * 2)
	return append(pdu, registersToBytes(r.Values)...), nil
}

func marshalEncapsulatedInterface(r EncapsulatedInterfaceRequest) ([]byte, error) {
	if len(r.Data) > PDUMaxLength-2 {
		return nil, ErrPDULength
	}
	out := make([]byte, 2, 2+len(r.Data))
	out[0] = FunctionEncapsulatedInterface
	out[1] = r.MEIType
	return append(out, r.Data...), nil
}
