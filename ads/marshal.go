package ads

import "errors"

// isADSResponse marks payload types that are answer frames. It is used to
// default the inner ADS state flags to FlagResponse during encoding.
type adSResponse interface{ isADSResponse() }

func (*ReadDeviceInfoResponse) isADSResponse()           {}
func (*ReadResponse) isADSResponse()                     {}
func (*WriteResponse) isADSResponse()                    {}
func (*ReadStateResponse) isADSResponse()                {}
func (*WriteControlResponse) isADSResponse()             {}
func (*AddDeviceNotificationResponse) isADSResponse()    {}
func (*DeleteDeviceNotificationResponse) isADSResponse() {}
func (*DeviceNotificationResponse) isADSResponse()       {}
func (*ReadWriteResponse) isADSResponse()                {}

func (*ReadDeviceInfoRequest) marshal(dst []byte) ([]byte, error) {
	return dst, nil
}

func (p *ReadDeviceInfoResponse) marshal(dst []byte) ([]byte, error) {
	if len(p.DeviceName) > 16 {
		return nil, ErrInvalid
	}
	dst = append(dst, p.MajorVersion, p.MinorVersion)
	dst = appendU16(dst, p.VersionBuild)
	name := make([]byte, 16)
	copy(name, p.DeviceName)
	dst = append(dst, name...)
	return dst, nil
}

func (p *ReadRequest) marshal(dst []byte) ([]byte, error) {
	dst = appendU32(dst, p.IndexGroup)
	dst = appendU32(dst, p.IndexOffset)
	dst = appendU32(dst, p.Length)
	return dst, nil
}

func (p *ReadResponse) marshal(dst []byte) ([]byte, error) {
	dst = appendU32(dst, p.Result)
	dst = appendU32(dst, uint32(len(p.Data)))
	dst = append(dst, p.Data...)
	return dst, nil
}

func (p *WriteRequest) marshal(dst []byte) ([]byte, error) {
	dst = appendU32(dst, p.IndexGroup)
	dst = appendU32(dst, p.IndexOffset)
	dst = appendU32(dst, uint32(len(p.Data)))
	dst = append(dst, p.Data...)
	return dst, nil
}

func (p *WriteResponse) marshal(dst []byte) ([]byte, error) {
	return appendU32(dst, p.Result), nil
}

func (*ReadStateRequest) marshal(dst []byte) ([]byte, error) { return dst, nil }

func (p *ReadStateResponse) marshal(dst []byte) ([]byte, error) {
	dst = appendU16(dst, p.ADSState)
	dst = appendU16(dst, p.DeviceState)
	return dst, nil
}

func (p *WriteControlRequest) marshal(dst []byte) ([]byte, error) {
	dst = appendU16(dst, p.ADSState)
	dst = appendU16(dst, p.DeviceState)
	dst = appendU32(dst, uint32(len(p.Data)))
	dst = append(dst, p.Data...)
	return dst, nil
}

func (p *WriteControlResponse) marshal(dst []byte) ([]byte, error) {
	return appendU32(dst, p.Result), nil
}

func (p *AddDeviceNotificationRequest) marshal(dst []byte) ([]byte, error) {
	dst = appendU32(dst, p.IndexGroup)
	dst = appendU32(dst, p.IndexOffset)
	dst = appendU32(dst, p.Length)
	dst = appendU32(dst, p.TransmissionMode)
	dst = appendU32(dst, p.MaxDelay)
	dst = appendU32(dst, p.CycleTime)
	if p.Reserved != 0 {
		return nil, errors.Join(ErrReserved, errors.New("ads: AddDeviceNotification reserved must be zero"))
	}
	dst = appendU32(dst, 0)
	return dst, nil
}

func (p *AddDeviceNotificationResponse) marshal(dst []byte) ([]byte, error) {
	dst = appendU32(dst, p.Result)
	dst = appendU32(dst, p.Handle)
	return dst, nil
}

func (p *DeleteDeviceNotificationRequest) marshal(dst []byte) ([]byte, error) {
	return appendU32(dst, p.Handle), nil
}

func (p *DeleteDeviceNotificationResponse) marshal(dst []byte) ([]byte, error) {
	return appendU32(dst, p.Result), nil
}

func (p *DeviceNotificationRequest) marshal(dst []byte) ([]byte, error) {
	if len(p.Samples) == 0 {
		return nil, errors.New("ads: notification frame requires at least one sample")
	}
	total := 4     // stamp count
	total += 4 + 4 // timestamp + sample count for the single stamp
	for _, s := range p.Samples {
		total += 4 + 4 + len(s.Data)
	}
	dst = appendU32(dst, uint32(total))
	dst = appendU32(dst, 1) // stamp count: single stamp
	dst = appendU32(dst, 0) // timestamp
	dst = appendU32(dst, uint32(len(p.Samples)))
	for _, s := range p.Samples {
		dst = appendU32(dst, s.Handle)
		dst = appendU32(dst, uint32(len(s.Data)))
		dst = append(dst, s.Data...)
	}
	return dst, nil
}

func (*DeviceNotificationResponse) marshal(dst []byte) ([]byte, error) { return dst, nil }

func (p *ReadWriteRequest) marshal(dst []byte) ([]byte, error) {
	dst = appendU32(dst, p.IndexGroup)
	dst = appendU32(dst, p.IndexOffset)
	dst = appendU32(dst, p.ReadLength)
	dst = appendU32(dst, uint32(len(p.Data)))
	dst = append(dst, p.Data...)
	return dst, nil
}

func (p *ReadWriteResponse) marshal(dst []byte) ([]byte, error) {
	dst = appendU32(dst, p.Result)
	dst = appendU32(dst, uint32(len(p.Data)))
	dst = append(dst, p.Data...)
	return dst, nil
}
