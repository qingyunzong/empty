package modbustcp

import (
	"errors"
	"testing"
)

func TestRequestRoundTrip(t *testing.T) {
	tests := []struct {
		name string
		in   any
		want []byte
	}{
		{
			name: "read coils",
			in:   ReadCoilsRequest{Address: 10, Quantity: 13},
			want: []byte{FunctionReadCoils, 0, 10, 0, 13},
		},
		{
			name: "read registers",
			in:   ReadHoldingRegistersRequest{Address: 1, Quantity: 2},
			want: []byte{FunctionReadHoldingRegisters, 0, 1, 0, 2},
		},
		{
			name: "write multiple coils",
			in:   WriteMultipleCoilsRequest{Address: 19, Values: []bool{true, false, true, false, false, false, false, false, true}},
			want: []byte{FunctionWriteMultipleCoils, 0, 19, 0, 9, 2, 0x05, 0x01},
		},
		{
			name: "write multiple registers",
			in:   WriteMultipleRegistersRequest{Address: 20, Values: []uint16{0x1122, 0x3344}},
			want: []byte{FunctionWriteMultipleRegisters, 0, 20, 0, 2, 4, 0x11, 0x22, 0x33, 0x44},
		},
		{
			name: "read write registers",
			in: ReadWriteMultipleRegistersRequest{
				ReadAddress:  1,
				ReadQuantity: 2,
				WriteAddress: 3,
				Values:       []uint16{9, 10},
			},
			want: []byte{FunctionReadWriteMultipleRegisters, 0, 1, 0, 2, 0, 3, 0, 2, 4, 0, 9, 0, 10},
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			pdu, err := MarshalRequest(tt.in)
			if err != nil {
				t.Fatalf("MarshalRequest: %v", err)
			}
			if !equalBytes(pdu, tt.want) {
				t.Fatalf("PDU = %x, want %x", pdu, tt.want)
			}
			decoded, err := UnmarshalPDU(pdu, Request)
			if err != nil {
				t.Fatalf("UnmarshalPDU: %v", err)
			}
			if !sameRequest(decoded, tt.in) {
				t.Fatalf("decoded = %#v, want %#v", decoded, tt.in)
			}
		})
	}
}

func TestResponseRoundTrip(t *testing.T) {
	tests := []struct {
		name string
		in   any
		want []byte
	}{
		{
			name: "read bits",
			in:   ReadBitsResponse{Values: []bool{true, false, true, false, false, false, false, false}},
			want: []byte{FunctionReadCoils, 1, 0x05},
		},
		{
			name: "read registers",
			in:   ReadRegistersResponse{Values: []uint16{1, 2}},
			want: []byte{FunctionReadHoldingRegisters, 4, 0, 1, 0, 2},
		},
		{
			name: "exception",
			in:   ExceptionResponse{FunctionCode: FunctionReadCoils, ExceptionCode: 2},
			want: []byte{FunctionReadCoils | 0x80, 2},
		},
		{
			name: "fifo",
			in:   ReadFIFOQueueResponse{FIFOCount: 2, Values: []uint16{7, 8}},
			want: []byte{FunctionReadFIFOQueue, 0, 6, 0, 2, 0, 7, 0, 8},
		},
		{
			name: "comm event log",
			in:   GetCommEventLogResponse{Status: 0, EventCount: 1, MessageCount: 2, Events: []byte{3, 4}},
			want: []byte{FunctionGetCommEventLog, 9, 0, 0, 0, 1, 0, 2, 3, 4},
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			pdu, err := MarshalResponse(tt.in)
			if err != nil {
				t.Fatalf("MarshalResponse: %v", err)
			}
			if !equalBytes(pdu, tt.want) {
				t.Fatalf("PDU = %x, want %x", pdu, tt.want)
			}
			if _, err := UnmarshalPDU(pdu, Response); err != nil {
				t.Fatalf("UnmarshalPDU: %v", err)
			}
		})
	}
}

func TestMalformedPDU(t *testing.T) {
	tests := []struct {
		name      string
		direction Direction
		pdu       []byte
		want      error
	}{
		{name: "empty", direction: Request, pdu: nil, want: ErrPDULength},
		{name: "exception request", direction: Request, pdu: []byte{FunctionReadCoils | 0x80, 2}, want: ErrExceptionCode},
		{name: "exception length", direction: Response, pdu: []byte{FunctionReadCoils | 0x80}, want: ErrExceptionCode},
		{name: "exception code zero", direction: Response, pdu: []byte{FunctionReadCoils | 0x80, 0}, want: ErrExceptionCode},
		{
			name:      "register byte count mismatch",
			direction: Request,
			pdu:       []byte{FunctionWriteMultipleRegisters, 0, 0, 0, 2, 3, 0, 1, 0},
			want:      ErrByteCount,
		},
		{
			name:      "coil byte count mismatch",
			direction: Request,
			pdu:       []byte{FunctionWriteMultipleCoils, 0, 0, 0, 9, 1, 5},
			want:      ErrByteCount,
		},
		{
			name:      "coil unused bits set",
			direction: Request,
			pdu:       []byte{FunctionWriteMultipleCoils, 0, 0, 0, 9, 2, 5, 0x02},
			want:      ErrValue,
		},
		{
			name:      "quantity zero",
			direction: Request,
			pdu:       []byte{FunctionReadCoils, 0, 0, 0, 0},
			want:      ErrQuantity,
		},
		{
			name:      "coil value",
			direction: Request,
			pdu:       []byte{FunctionWriteSingleCoil, 0, 0, 0x01, 0x02},
			want:      ErrValue,
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			_, err := UnmarshalPDU(tt.pdu, tt.direction)
			if !errors.Is(err, tt.want) {
				t.Fatalf("UnmarshalPDU error = %v, want %v", err, tt.want)
			}
		})
	}
}

func TestFileRecordValidation(t *testing.T) {
	request := ReadFileRecordRequest{Records: []FileReadRequest{{
		ReferenceType: 6,
		FileNumber:    4,
		RecordNumber:  5,
		RecordLength:  2,
	}}}
	pdu, err := MarshalRequest(request)
	if err != nil {
		t.Fatalf("MarshalRequest: %v", err)
	}
	if _, err := UnmarshalPDU(pdu, Request); err != nil {
		t.Fatalf("valid request rejected: %v", err)
	}

	bad := append([]byte(nil), pdu...)
	bad[1] = 8
	if _, err := UnmarshalPDU(bad, Request); !errors.Is(err, ErrFileRecord) {
		t.Fatalf("bad record length error = %v, want %v", err, ErrFileRecord)
	}
}

func TestRawPDU(t *testing.T) {
	raw := RawPDU{FunctionCode: 65, Data: []byte{1, 2, 3}}
	pdu, err := MarshalRequest(raw)
	if err != nil {
		t.Fatalf("MarshalRequest: %v", err)
	}
	decoded, err := UnmarshalPDU(pdu, Request)
	if err != nil {
		t.Fatalf("UnmarshalPDU: %v", err)
	}
	got, ok := decoded.(RawPDU)
	if !ok || got.FunctionCode != 65 || !equalBytes(got.Data, raw.Data) {
		t.Fatalf("decoded = %#v", decoded)
	}
}

func TestReportServerIDIndicator(t *testing.T) {
	if _, err := UnmarshalPDU([]byte{FunctionReportServerID, 1, 0x02}, Response); !errors.Is(err, ErrValue) {
		t.Fatalf("indicator error = %v, want %v", err, ErrValue)
	}
	decoded, err := UnmarshalPDU([]byte{FunctionReportServerID, 1, 0x03, 9}, Response)
	if err != nil {
		t.Fatalf("valid response rejected: %v", err)
	}
	response := decoded.(ReportServerIDResponse)
	if !response.Running || response.ServerID != 1 || !equalBytes(response.AdditionalData, []byte{9}) {
		t.Fatalf("unexpected response: %#v", response)
	}
}

func FuzzUnmarshalNoPanic(f *testing.F) {
	f.Add([]byte{FunctionWriteMultipleRegisters, 0, 0, 0, 1, 2, 0, 1}, byte(Request))
	f.Add([]byte{FunctionReadCoils, 1, 5}, byte(Response))
	f.Fuzz(func(t *testing.T, pdu []byte, direction byte) {
		if direction > 1 {
			direction = direction % 2
		}
		_, _ = UnmarshalPDU(pdu, Direction(direction))
	})
}

func equalBytes(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

func sameRequest(a, b any) bool {
	switch want := b.(type) {
	case ReadCoilsRequest:
		got, ok := a.(ReadCoilsRequest)
		return ok && got == want
	case ReadHoldingRegistersRequest:
		got, ok := a.(ReadHoldingRegistersRequest)
		return ok && got == want
	case WriteMultipleCoilsRequest:
		got, ok := a.(WriteMultipleCoilsRequest)
		return ok && got.Address == want.Address && len(got.Values) == len(want.Values) && boolSliceEqual(got.Values, want.Values)
	case WriteMultipleRegistersRequest:
		got, ok := a.(WriteMultipleRegistersRequest)
		return ok && got.Address == want.Address && uint16SliceEqual(got.Values, want.Values)
	case ReadWriteMultipleRegistersRequest:
		got, ok := a.(ReadWriteMultipleRegistersRequest)
		return ok && got.ReadAddress == want.ReadAddress && got.ReadQuantity == want.ReadQuantity &&
			got.WriteAddress == want.WriteAddress && uint16SliceEqual(got.Values, want.Values)
	default:
		return false
	}
}

func boolSliceEqual(a, b []bool) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

func uint16SliceEqual(a, b []uint16) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
