package modbustcp

const (
	FunctionReadCoils                  uint8 = 0x01
	FunctionReadDiscreteInputs         uint8 = 0x02
	FunctionReadHoldingRegisters       uint8 = 0x03
	FunctionReadInputRegisters         uint8 = 0x04
	FunctionWriteSingleCoil            uint8 = 0x05
	FunctionWriteSingleRegister        uint8 = 0x06
	FunctionReadExceptionStatus        uint8 = 0x07
	FunctionDiagnostics                uint8 = 0x08
	FunctionGetCommEventCounter        uint8 = 0x0B
	FunctionGetCommEventLog            uint8 = 0x0C
	FunctionWriteMultipleCoils         uint8 = 0x0F
	FunctionWriteMultipleRegisters     uint8 = 0x10
	FunctionReportServerID             uint8 = 0x11
	FunctionReadFileRecord             uint8 = 0x14
	FunctionWriteFileRecord            uint8 = 0x15
	FunctionMaskWriteRegister          uint8 = 0x16
	FunctionReadWriteMultipleRegisters uint8 = 0x17
	FunctionReadFIFOQueue              uint8 = 0x18
	FunctionEncapsulatedInterface      uint8 = 0x2B
)

type Direction uint8

const (
	Request Direction = iota
	Response
)

type RawPDU struct {
	FunctionCode uint8
	Data         []byte
}

type ExceptionResponse struct {
	FunctionCode  uint8
	ExceptionCode uint8
}

type ReadCoilsRequest struct {
	Address  uint16
	Quantity uint16
}

type ReadDiscreteInputsRequest struct {
	Address  uint16
	Quantity uint16
}

type ReadHoldingRegistersRequest struct {
	Address  uint16
	Quantity uint16
}

type ReadInputRegistersRequest struct {
	Address  uint16
	Quantity uint16
}

type ReadBitsResponse struct {
	FunctionCode uint8
	Values       []bool
}

type ReadRegistersResponse struct {
	FunctionCode uint8
	Values       []uint16
}

type WriteSingleCoilRequest struct {
	Address uint16
	On      bool
}

type WriteSingleRegisterRequest struct {
	Address uint16
	Value   uint16
}

type WriteSingleCoilResponse = WriteSingleCoilRequest
type WriteSingleRegisterResponse = WriteSingleRegisterRequest

type ReadExceptionStatusRequest struct{}

type ReadExceptionStatusResponse struct {
	Status uint8
}

type DiagnosticsRequest struct {
	SubFunction uint16
	Data        []byte
}

type DiagnosticsResponse = DiagnosticsRequest

type GetCommEventCounterRequest struct{}

type GetCommEventCounterResponse struct {
	Status     uint16
	EventCount uint16
}

type GetCommEventLogRequest struct{}

type GetCommEventLogResponse struct {
	Status       uint16
	EventCount   uint16
	MessageCount uint16
	Events       []byte
}

type WriteMultipleCoilsRequest struct {
	Address uint16
	Values  []bool
}

type WriteMultipleRegistersRequest struct {
	Address uint16
	Values  []uint16
}

type WriteMultipleCoilsResponse struct {
	Address  uint16
	Quantity uint16
}

type WriteMultipleRegistersResponse struct {
	Address  uint16
	Quantity uint16
}

type ReportServerIDRequest struct{}

type ReportServerIDResponse struct {
	ServerID       uint8
	Running        bool
	AdditionalData []byte
}

type ReadFileRecordRequest struct {
	Records []FileReadRequest
}

type FileReadRequest struct {
	ReferenceType uint8
	FileNumber    uint16
	RecordNumber  uint16
	RecordLength  uint16
}

type ReadFileRecordResponse struct {
	Records []FileReadResponse
}

type FileReadResponse struct {
	RecordLength uint8
	Data         []byte
}

type WriteFileRecordRequest struct {
	Records []FileWriteRecord
}

type FileWriteRecord struct {
	ReferenceType uint8
	FileNumber    uint16
	RecordNumber  uint16
	RecordLength  uint16
	Data          []byte
}

type WriteFileRecordResponse = WriteFileRecordRequest

type MaskWriteRegisterRequest struct {
	Address uint16
	AndMask uint16
	OrMask  uint16
}

type MaskWriteRegisterResponse = MaskWriteRegisterRequest

type ReadWriteMultipleRegistersRequest struct {
	ReadAddress  uint16
	ReadQuantity uint16
	WriteAddress uint16
	Values       []uint16
}

type ReadFIFOQueueRequest struct {
	Address uint16
}

type ReadFIFOQueueResponse struct {
	FIFOCount uint16
	Values    []uint16
}

type EncapsulatedInterfaceRequest struct {
	MEIType uint8
	Data    []byte
}

type EncapsulatedInterfaceResponse = EncapsulatedInterfaceRequest
