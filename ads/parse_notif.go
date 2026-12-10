package ads

func parseAddNotification(c *cursor, isResponse bool, limit int) (Payload, error) {
	if isResponse {
		result, err := c.u32()
		if err != nil {
			return nil, err
		}
		handle, err := c.u32()
		if err != nil {
			return nil, err
		}
		if c.remaining() != 0 {
			return nil, ErrLengthMismatch
		}
		return &AddDeviceNotificationResponse{Result: result, Handle: handle}, nil
	}
	group, err := c.u32()
	if err != nil {
		return nil, err
	}
	offset, err := c.u32()
	if err != nil {
		return nil, err
	}
	length, err := c.u32()
	if err != nil {
		return nil, err
	}
	mode, err := c.u32()
	if err != nil {
		return nil, err
	}
	maxDelay, err := c.u32()
	if err != nil {
		return nil, err
	}
	cycle, err := c.u32()
	if err != nil {
		return nil, err
	}
	reserved, err := c.u32()
	if err != nil {
		return nil, err
	}
	if c.remaining() != 0 {
		return nil, ErrLengthMismatch
	}
	if reserved != 0 {
		return nil, ErrReserved
	}
	if err := checkLimit(length, limit); err != nil {
		return nil, err
	}
	return &AddDeviceNotificationRequest{
		IndexGroup:       group,
		IndexOffset:      offset,
		Length:           length,
		TransmissionMode: mode,
		MaxDelay:         maxDelay,
		CycleTime:        cycle,
		Reserved:         reserved,
	}, nil
}

func parseDelNotification(c *cursor, isResponse bool) (Payload, error) {
	if isResponse {
		result, err := c.u32()
		if err != nil {
			return nil, err
		}
		if c.remaining() != 0 {
			return nil, ErrLengthMismatch
		}
		return &DeleteDeviceNotificationResponse{Result: result}, nil
	}
	handle, err := c.u32()
	if err != nil {
		return nil, err
	}
	if c.remaining() != 0 {
		return nil, ErrLengthMismatch
	}
	return &DeleteDeviceNotificationRequest{Handle: handle}, nil
}

// parseDeviceNotification first walks every stamp and sample to validate all
// declared lengths against the actual body size, allocating only after the
// whole structure is proven consistent.
func parseDeviceNotification(c *cursor, isResponse bool, limit int) (Payload, error) {
	if isResponse {
		if c.remaining() != 0 {
			return nil, ErrLengthMismatch
		}
		return &DeviceNotificationResponse{}, nil
	}

	totalLen, err := c.u32()
	if err != nil {
		return nil, err
	}
	if uint64(totalLen) != uint64(c.remaining()) {
		return nil, ErrLengthMismatch
	}
	if err := checkLimit(totalLen, limit); err != nil {
		return nil, err
	}

	stampCount, err := c.u32()
	if err != nil {
		return nil, err
	}
	if stampCount == 0 {
		return nil, errEmptyNotification
	}

	type sampleRef struct {
		handle uint32
		offset int
		size   int
	}
	type stampRef struct {
		samples []sampleRef
	}

	stamps := make([]stampRef, 0, stampCount)
	totalSamples := 0
	for i := uint32(0); i < stampCount; i++ {
		if _, err := c.u32(); err != nil { // timestamp
			return nil, err
		}
		nSamples, err := c.u32()
		if err != nil {
			return nil, err
		}
		if nSamples == 0 {
			return nil, errEmptyNotification
		}
		if uint64(totalSamples)+uint64(nSamples) > uint64(1<<31) {
			return nil, ErrTooLarge
		}
		refs := make([]sampleRef, 0, nSamples)
		for j := uint32(0); j < nSamples; j++ {
			handle, err := c.u32()
			if err != nil {
				return nil, err
			}
			size, err := c.u32()
			if err != nil {
				return nil, err
			}
			if err := checkLimit(size, limit); err != nil {
				return nil, err
			}
			if c.pos+int(size) > len(c.b) {
				return nil, ErrTruncated
			}
			refs = append(refs, sampleRef{handle: handle, offset: c.pos, size: int(size)})
			c.pos += int(size)
		}
		stamps = append(stamps, stampRef{samples: refs})
		totalSamples += len(refs)
	}
	if c.remaining() != 0 {
		return nil, ErrLengthMismatch
	}

	req := &DeviceNotificationRequest{Samples: make([]NotificationSample, 0, totalSamples)}
	for _, s := range stamps {
		for _, ref := range s.samples {
			var data []byte
			if ref.size > 0 {
				data = make([]byte, ref.size)
				copy(data, c.b[ref.offset:ref.offset+ref.size])
			}
			req.Samples = append(req.Samples, NotificationSample{Handle: ref.handle, Data: data})
		}
	}
	return req, nil
}

func parseReadWrite(c *cursor, isResponse bool, limit int) (Payload, error) {
	if isResponse {
		result, err := c.u32()
		if err != nil {
			return nil, err
		}
		declared, err := c.u32()
		if err != nil {
			return nil, err
		}
		if err := checkLimit(declared, limit); err != nil {
			return nil, err
		}
		data, err := c.bytes(int(declared))
		if err != nil {
			return nil, err
		}
		if c.remaining() != 0 {
			return nil, ErrLengthMismatch
		}
		return &ReadWriteResponse{Result: result, Data: data}, nil
	}
	group, err := c.u32()
	if err != nil {
		return nil, err
	}
	offset, err := c.u32()
	if err != nil {
		return nil, err
	}
	readLength, err := c.u32()
	if err != nil {
		return nil, err
	}
	writeLength, err := c.u32()
	if err != nil {
		return nil, err
	}
	if err := checkLimit(readLength, limit); err != nil {
		return nil, err
	}
	if err := checkLimit(writeLength, limit); err != nil {
		return nil, err
	}
	data, err := c.bytes(int(writeLength))
	if err != nil {
		return nil, err
	}
	if c.remaining() != 0 {
		return nil, ErrLengthMismatch
	}
	return &ReadWriteRequest{
		IndexGroup:  group,
		IndexOffset: offset,
		ReadLength:  readLength,
		Data:        data,
	}, nil
}
