package modbustcp

import "testing"

func TestMarshalLimits(t *testing.T) {
	tests := []struct {
		name    string
		request any
	}{
		{
			name:    "too many write coils",
			request: WriteMultipleCoilsRequest{Values: make([]bool, maxWriteMultipleCoils+1)},
		},
		{
			name:    "too many write registers",
			request: WriteMultipleRegistersRequest{Values: make([]uint16, maxWriteMultipleRegisters+1)},
		},
		{
			name: "file record oversized",
			request: WriteFileRecordRequest{Records: []FileWriteRecord{{
				ReferenceType: 6,
				RecordLength:  PDUMaxLength/2 + 1,
				Data:          []byte{0, 1},
			}}},
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			if _, err := MarshalRequest(tt.request); err == nil {
				t.Fatal("MarshalRequest expected error")
			}
		})
	}
}

func TestDecodeFileRecordOverflowNoPanic(t *testing.T) {
	pdu := []byte{
		FunctionWriteFileRecord, 11,
		6, 0, 1, 0, 2, 0xff, 0xff,
		0, 1, 0, 2,
	}
	if _, err := UnmarshalPDU(pdu, Request); err == nil {
		t.Fatal("UnmarshalPDU expected overflow error")
	}
}
