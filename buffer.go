package ospfv3

// Decoder reuses one Packet and one LSA value across calls. It is not safe
// for concurrent use; create one Decoder per goroutine. The returned values
// remain valid until the next call on the same Decoder.
type Decoder struct {
	packet Packet
	lsa    LSA
}

// NewDecoder returns a reusable decoder.
func NewDecoder() *Decoder { return &Decoder{} }

// Packet decodes a complete packet into the decoder's reusable Packet.
func (d *Decoder) Packet(data []byte) (*Packet, error) {
	if err := d.packet.UnmarshalBinary(data); err != nil {
		return nil, err
	}
	return &d.packet, nil
}

// LSA decodes a complete LSA into the decoder's reusable LSA.
func (d *Decoder) LSA(data []byte) (*LSA, error) {
	if err := d.lsa.UnmarshalBinary(data); err != nil {
		return nil, err
	}
	return &d.lsa, nil
}

// Encoder reuses its output buffer across calls. It is not safe for
// concurrent use; create one Encoder per goroutine. Returned slices are
// valid until the next call on the same Encoder.
type Encoder struct {
	buf []byte
}

// NewEncoder returns a reusable encoder.
func NewEncoder() *Encoder { return &Encoder{} }

// LSA encodes l into the encoder's reusable buffer.
func (e *Encoder) LSA(l *LSA) ([]byte, error) {
	n, err := l.bodyLen()
	if err != nil {
		return nil, err
	}
	e.buf = resizeBytes(e.buf, LSAHeaderLen+n)
	if _, err := l.MarshalTo(e.buf); err != nil {
		return nil, err
	}
	return e.buf, nil
}

// Packet encodes p into the encoder's reusable buffer.
func (e *Encoder) Packet(p *Packet) ([]byte, error) {
	_, n, err := p.packetBodyType()
	if err != nil {
		return nil, err
	}
	e.buf = resizeBytes(e.buf, HeaderLen+n)
	if _, err := p.MarshalTo(e.buf); err != nil {
		return nil, err
	}
	return e.buf, nil
}

func resizeBytes(b []byte, n int) []byte {
	if cap(b) >= n {
		return b[:n]
	}
	return make([]byte, n)
}
