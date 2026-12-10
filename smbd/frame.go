package smbd

import (
	"encoding/binary"
	"math"
)

// NegotiateRequest is the SMBD negotiation request sent by the initiator
// as the first message of a connection.
type NegotiateRequest struct {
	MinVersion        uint16
	MaxVersion        uint16
	CreditsRequested  uint16
	PreferredSendSize uint32
	MaxReceiveSize    uint32
	MaxFragmentedSize uint32
}

// NegotiateResponse is the SMBD negotiation response sent by the
// acceptor as the first message of a connection.
type NegotiateResponse struct {
	MinVersion        uint16
	MaxVersion        uint16
	NegotiatedVersion uint16
	CreditsRequested  uint16
	CreditsGranted    uint16
	Status            uint32
	MaxReadWriteSize  uint32
	PreferredSendSize uint32
	MaxReceiveSize    uint32
	MaxFragmentedSize uint32
}

// DataTransfer is the SMBD data transfer message carrying RDMA control
// information and an optional upper-layer payload.
type DataTransfer struct {
	CreditsRequested    uint16
	CreditsGranted      uint16
	Flags               uint16
	RemainingDataLength uint32
	DataOffset          uint32
	DataLength          uint32
	Data                []byte
}

func validateVersionRange(minV, maxV uint16) error {
	if minV == 0 || maxV == 0 {
		return ErrVersionRange
	}
	if minV > maxV {
		return ErrVersionRange
	}
	if !validVersion(minV) || !validVersion(maxV) {
		return ErrInvalidVersion
	}
	return nil
}

func (f *NegotiateRequest) validate() error {
	return validateVersionRange(f.MinVersion, f.MaxVersion)
}

func (f *NegotiateRequest) appendTo(dst []byte) []byte {
	var hdr [HeaderSize]byte
	binary.LittleEndian.PutUint16(hdr[0:2], f.MinVersion)
	binary.LittleEndian.PutUint16(hdr[2:4], f.MaxVersion)
	// hdr[4:6] reserved, zero.
	binary.LittleEndian.PutUint16(hdr[6:8], f.CreditsRequested)
	binary.LittleEndian.PutUint32(hdr[8:12], f.PreferredSendSize)
	binary.LittleEndian.PutUint32(hdr[12:16], f.MaxReceiveSize)
	binary.LittleEndian.PutUint32(hdr[16:20], f.MaxFragmentedSize)
	return append(dst, hdr[:]...)
}

func parseNegotiateRequest(b []byte) (*NegotiateRequest, error) {
	f := &NegotiateRequest{
		MinVersion:        binary.LittleEndian.Uint16(b[0:2]),
		MaxVersion:        binary.LittleEndian.Uint16(b[2:4]),
		CreditsRequested:  binary.LittleEndian.Uint16(b[6:8]),
		PreferredSendSize: binary.LittleEndian.Uint32(b[8:12]),
		MaxReceiveSize:    binary.LittleEndian.Uint32(b[12:16]),
		MaxFragmentedSize: binary.LittleEndian.Uint32(b[16:20]),
	}
	if err := f.validate(); err != nil {
		return nil, err
	}
	return f, nil
}

func (f *NegotiateResponse) validate() error {
	if err := validateVersionRange(f.MinVersion, f.MaxVersion); err != nil {
		return err
	}
	if !validVersion(f.NegotiatedVersion) {
		return ErrInvalidVersion
	}
	if f.NegotiatedVersion < f.MinVersion || f.NegotiatedVersion > f.MaxVersion {
		return ErrVersionRange
	}
	return nil
}

func (f *NegotiateResponse) appendTo(dst []byte) []byte {
	var hdr [negotiateResponseSize]byte
	binary.LittleEndian.PutUint16(hdr[0:2], f.MinVersion)
	binary.LittleEndian.PutUint16(hdr[2:4], f.MaxVersion)
	binary.LittleEndian.PutUint16(hdr[4:6], f.NegotiatedVersion)
	// hdr[6:8] reserved, zero.
	binary.LittleEndian.PutUint16(hdr[8:10], f.CreditsRequested)
	binary.LittleEndian.PutUint16(hdr[10:12], f.CreditsGranted)
	binary.LittleEndian.PutUint32(hdr[12:16], f.Status)
	binary.LittleEndian.PutUint32(hdr[16:20], f.MaxReadWriteSize)
	binary.LittleEndian.PutUint32(hdr[20:24], f.PreferredSendSize)
	binary.LittleEndian.PutUint32(hdr[24:28], f.MaxReceiveSize)
	binary.LittleEndian.PutUint32(hdr[28:32], f.MaxFragmentedSize)
	return append(dst, hdr[:]...)
}

func parseNegotiateResponse(b []byte) (*NegotiateResponse, error) {
	f := &NegotiateResponse{
		MinVersion:        binary.LittleEndian.Uint16(b[0:2]),
		MaxVersion:        binary.LittleEndian.Uint16(b[2:4]),
		NegotiatedVersion: binary.LittleEndian.Uint16(b[4:6]),
		CreditsRequested:  binary.LittleEndian.Uint16(b[8:10]),
		CreditsGranted:    binary.LittleEndian.Uint16(b[10:12]),
		Status:            binary.LittleEndian.Uint32(b[12:16]),
		MaxReadWriteSize:  binary.LittleEndian.Uint32(b[16:20]),
		PreferredSendSize: binary.LittleEndian.Uint32(b[20:24]),
		MaxReceiveSize:    binary.LittleEndian.Uint32(b[24:28]),
		MaxFragmentedSize: binary.LittleEndian.Uint32(b[28:32]),
	}
	if err := f.validate(); err != nil {
		return nil, err
	}
	return f, nil
}

func (f *DataTransfer) validate() error {
	if f.Flags&^FlagResponseRequested != 0 {
		return ErrFlags
	}
	if f.CreditsGranted == 0 {
		return ErrCredits
	}
	offset := f.DataOffset
	if len(f.Data) > 0 && offset == 0 {
		offset = HeaderSize
	}
	return validateDataLayout(f.RemainingDataLength, offset, uint64(len(f.Data)))
}

// validateDataLayout checks the offset/length invariants of a data
// transfer message and is shared by the encoder and the decoder.
func validateDataLayout(remaining, offset uint32, length uint64) error {
	if length == 0 {
		if offset != 0 {
			return ErrDataOffset
		}
		if remaining != 0 {
			return ErrRemainingLength
		}
		return nil
	}
	if offset < HeaderSize {
		return ErrDataOffset
	}
	if uint64(offset)+length > math.MaxUint32 {
		return ErrDataLength
	}
	return nil
}

func (f *DataTransfer) appendTo(dst []byte) []byte {
	offset := f.DataOffset
	length := uint32(len(f.Data))
	if length > 0 && offset == 0 {
		offset = HeaderSize
	}
	var hdr [HeaderSize]byte
	binary.LittleEndian.PutUint16(hdr[0:2], f.CreditsRequested)
	binary.LittleEndian.PutUint16(hdr[2:4], f.CreditsGranted)
	binary.LittleEndian.PutUint16(hdr[4:6], f.Flags)
	// hdr[6:8] reserved, zero.
	binary.LittleEndian.PutUint32(hdr[8:12], f.RemainingDataLength)
	binary.LittleEndian.PutUint32(hdr[12:16], offset)
	binary.LittleEndian.PutUint32(hdr[16:20], length)
	// hdr[20:24] padding, zero.
	dst = append(dst, hdr[:]...)
	for pad := int(offset) - HeaderSize; pad > 0; pad-- {
		dst = append(dst, 0)
	}
	return append(dst, f.Data...)
}

// dataMessageLen validates a data transfer header and returns the total
// message length in bytes, including header, padding and payload.
func dataMessageLen(b []byte) (int, error) {
	flags := binary.LittleEndian.Uint16(b[4:6])
	if flags&^FlagResponseRequested != 0 {
		return 0, ErrFlags
	}
	if binary.LittleEndian.Uint16(b[2:4]) == 0 {
		return 0, ErrCredits
	}
	remaining := binary.LittleEndian.Uint32(b[8:12])
	offset := binary.LittleEndian.Uint32(b[12:16])
	length := binary.LittleEndian.Uint32(b[16:20])
	if err := validateDataLayout(remaining, offset, uint64(length)); err != nil {
		return 0, err
	}
	if length == 0 {
		return HeaderSize, nil
	}
	return int(uint64(offset) + uint64(length)), nil
}

func parseDataTransfer(b []byte, msgLen int) *DataTransfer {
	offset := binary.LittleEndian.Uint32(b[12:16])
	length := binary.LittleEndian.Uint32(b[16:20])
	f := &DataTransfer{
		CreditsRequested:    binary.LittleEndian.Uint16(b[0:2]),
		CreditsGranted:      binary.LittleEndian.Uint16(b[2:4]),
		Flags:               binary.LittleEndian.Uint16(b[4:6]),
		RemainingDataLength: binary.LittleEndian.Uint32(b[8:12]),
		DataOffset:          offset,
		DataLength:          length,
	}
	if length > 0 {
		data := make([]byte, length)
		copy(data, b[offset:msgLen])
		f.Data = data
	}
	return f
}
