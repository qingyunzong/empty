package modbustcp

import "testing"

func TestAllStandardFunctionCodes(t *testing.T) {
	requests := []any{
		ReadCoilsRequest{Address: 1, Quantity: 2},
		ReadDiscreteInputsRequest{Address: 1, Quantity: 2},
		ReadHoldingRegistersRequest{Address: 1, Quantity: 2},
		ReadInputRegistersRequest{Address: 1, Quantity: 2},
		WriteSingleCoilRequest{Address: 1, On: true},
		WriteSingleRegisterRequest{Address: 1, Value: 2},
		ReadExceptionStatusRequest{},
		DiagnosticsRequest{SubFunction: 0, Data: []byte{0xab, 0xcd}},
		GetCommEventCounterRequest{},
		GetCommEventLogRequest{},
		WriteMultipleCoilsRequest{Address: 1, Values: []bool{true, false}},
		WriteMultipleRegistersRequest{Address: 1, Values: []uint16{2, 3}},
		ReportServerIDRequest{},
		ReadFileRecordRequest{Records: []FileReadRequest{{ReferenceType: 6, FileNumber: 1, RecordNumber: 2, RecordLength: 3}}},
		WriteFileRecordRequest{Records: []FileWriteRecord{{ReferenceType: 6, FileNumber: 1, RecordNumber: 2, RecordLength: 1, Data: []byte{0, 3}}}},
		MaskWriteRegisterRequest{Address: 1, AndMask: 2, OrMask: 3},
		ReadWriteMultipleRegistersRequest{ReadAddress: 1, ReadQuantity: 2, WriteAddress: 3, Values: []uint16{4}},
		ReadFIFOQueueRequest{Address: 1},
		EncapsulatedInterfaceRequest{MEIType: 13, Data: []byte{1, 2}},
	}

	seen := map[uint8]bool{}
	for _, request := range requests {
		pdu, err := MarshalRequest(request)
		if err != nil {
			t.Fatalf("MarshalRequest(%T): %v", request, err)
		}
		seen[pdu[0]] = true
		if _, err := UnmarshalPDU(pdu, Request); err != nil {
			t.Fatalf("request %#v not decodable: %v", request, err)
		}
		if pdu[0] != FunctionReadFileRecord && pdu[0] != FunctionWriteFileRecord {
			adu, err := MarshalADU(1, 2, pdu)
			if err != nil {
				t.Fatalf("MarshalADU: %v", err)
			}
			parsed, err := ParseADU(adu)
			if err != nil {
				t.Fatalf("ParseADU: %v", err)
			}
			if parsed.PDULength != len(pdu) {
				t.Fatalf("PDU length = %d, want %d", parsed.PDULength, len(pdu))
			}
		}
	}

	responses := []any{
		ReadBitsResponse{FunctionCode: FunctionReadCoils, Values: []bool{true, false}},
		ReadBitsResponse{FunctionCode: FunctionReadDiscreteInputs, Values: []bool{true, false}},
		ReadRegistersResponse{FunctionCode: FunctionReadHoldingRegisters, Values: []uint16{1}},
		ReadRegistersResponse{FunctionCode: FunctionReadInputRegisters, Values: []uint16{1}},
		WriteSingleCoilResponse{Address: 1, On: true},
		WriteSingleRegisterResponse{Address: 1, Value: 2},
		ReadExceptionStatusResponse{Status: 7},
		DiagnosticsResponse{SubFunction: 0, Data: []byte{0xab, 0xcd}},
		GetCommEventCounterResponse{Status: 0, EventCount: 9},
		GetCommEventLogResponse{Status: 0, EventCount: 1, MessageCount: 2, Events: []byte{3, 4}},
		WriteMultipleCoilsResponse{Address: 1, Quantity: 2},
		WriteMultipleRegistersResponse{Address: 1, Quantity: 2},
		ReportServerIDResponse{ServerID: 1, Running: true, AdditionalData: []byte{9}},
		ReadFileRecordResponse{Records: []FileReadResponse{{RecordLength: 1, Data: []byte{0, 2}}}},
		WriteFileRecordResponse{Records: []FileWriteRecord{{ReferenceType: 6, FileNumber: 1, RecordNumber: 2, RecordLength: 1, Data: []byte{0, 3}}}},
		MaskWriteRegisterResponse{Address: 1, AndMask: 2, OrMask: 3},
		ReadRegistersResponse{FunctionCode: FunctionReadWriteMultipleRegisters, Values: []uint16{1, 2}},
		ReadFIFOQueueResponse{FIFOCount: 1, Values: []uint16{2}},
		EncapsulatedInterfaceResponse{MEIType: 13, Data: []byte{1, 2}},
	}

	for _, response := range responses {
		pdu, err := MarshalResponse(response)
		if err != nil {
			t.Fatalf("MarshalResponse(%T): %v", response, err)
		}
		seen[pdu[0]] = true
		if _, err := UnmarshalPDU(pdu, Response); err != nil {
			t.Fatalf("response %#v not decodable: %v", response, err)
		}
	}

	for function := uint8(1); function < 0x2c; function++ {
		switch function {
		case 9, 10, 13, 0x0e, 0x12, 0x13, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
			0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a:
			continue
		}
		if !seen[function] {
			t.Fatalf("standard function code 0x%02x has no coverage", function)
		}
	}
}
