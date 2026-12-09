package llmnr

// Decoder parses LLMNR packets. A Decoder holds no per-message state and is
// safe for concurrent use by multiple goroutines.
type Decoder struct {
	config Config
}

// Config controls optional decoder relaxations. The zero value is fully
// strict; relaxation fields are only consulted when Strict is false.
type Config struct {
	// Strict enforces every RFC 4795 constraint. Set it false to enable the
	// individual Allow* relaxations below.
	Strict bool

	// AllowTentative accepts a set T bit instead of rejecting it.
	AllowTentative bool
	// AllowReserved accepts non-zero opcode/Z bits and query RCODE.
	AllowReserved bool
	// AllowQuestionFlags accepts C/TC bits set on a query.
	AllowQuestionFlags bool

	// AllowMultipleQuestions permits QDCOUNT greater than one.
	AllowMultipleQuestions bool
	// AllowAuthority permits entries in the authority section.
	AllowAuthority bool
	// AllowQueryAnswers permits answer records inside a query.
	AllowQueryAnswers bool
	// IgnoreTrailing accepts unconsumed bytes after the final section.
	IgnoreTrailing bool

	// MaxNameLen overrides MaxNameLen when greater than zero.
	MaxNameLen int
	// MaxTCPFrame overrides the default maximum TCP frame payload.
	MaxTCPFrame int
}

var defaultDecoder = &Decoder{config: Config{Strict: true}}

// NewDecoder returns a strict decoder.
func NewDecoder() *Decoder {
	return &Decoder{config: Config{Strict: true}}
}

// NewDecoderWithConfig returns a decoder using the supplied configuration.
func NewDecoderWithConfig(config Config) *Decoder {
	return &Decoder{config: config}
}

// Decode parses packet into a freshly allocated Message.
func (d *Decoder) Decode(packet []byte) (*Message, error) {
	msg := &Message{}
	if err := d.DecodeInto(msg, packet); err != nil {
		return nil, err
	}
	return msg, nil
}

// Decode parses packet with the strict default decoder.
func Decode(packet []byte) (*Message, error) {
	return defaultDecoder.Decode(packet)
}

// DecodeInto parses packet into msg, reusing its backing arrays. Decoded
// RDATA slices alias packet; everything else is copied into msg storage.
func (d *Decoder) DecodeInto(msg *Message, packet []byte) error {
	if msg == nil {
		panic("llmnr: DecodeInto target is nil")
	}
	if len(packet) < HeaderLen {
		return ErrShortPacket
	}

	msg.Reset()

	header := Header{
		ID:      beUint16(packet[0:2]),
		Flags:   Flags(beUint16(packet[2:4])),
		QDCount: beUint16(packet[4:6]),
		ANCount: beUint16(packet[6:8]),
		NSCount: beUint16(packet[8:10]),
		ARCount: beUint16(packet[10:12]),
	}
	msg.Header = header

	if err := validateFlags(header, d.config); err != nil {
		return err
	}
	if err := validateCounts(header, d.config); err != nil {
		return err
	}
	if err := growSections(msg, header, len(packet)); err != nil {
		return err
	}

	offset := HeaderLen

	for i := uint16(0); i < header.QDCount; i++ {
		question := Question{}
		newOffset, err := d.parseName(packet, offset, msg, &question.Name)
		if err != nil {
			return err
		}
		offset = newOffset
		if offset+4 > len(packet) {
			return ErrTruncated
		}
		question.Type = beUint16(packet[offset : offset+2])
		question.Class = beUint16(packet[offset+2 : offset+4])
		offset += 4
		msg.Questions = append(msg.Questions, question)
	}

	parseRecords := func(count uint16, target *[]ResourceRecord) error {
		start := len(msg.recordBacking)
		for i := uint16(0); i < count; i++ {
			record := ResourceRecord{}
			newOffset, err := d.parseName(packet, offset, msg, &record.Name)
			if err != nil {
				return err
			}
			offset = newOffset
			if offset+10 > len(packet) {
				return ErrTruncated
			}
			record.Type = beUint16(packet[offset : offset+2])
			record.Class = beUint16(packet[offset+2 : offset+4])
			record.TTL = beUint32(packet[offset+4 : offset+8])
			rdLen := int(beUint16(packet[offset+8 : offset+10]))
			offset += 10
			if rdLen > len(packet)-offset {
				return ErrRDataOutOfBounds
			}
			record.RData = packet[offset : offset+rdLen]
			offset += rdLen
			msg.recordBacking = append(msg.recordBacking, record)
		}
		*target = msg.recordBacking[start:]
		return nil
	}

	if err := parseRecords(header.ANCount, &msg.Answers); err != nil {
		return err
	}
	if err := parseRecords(header.NSCount, &msg.Authority); err != nil {
		return err
	}
	if err := parseRecords(header.ARCount, &msg.Additional); err != nil {
		return err
	}

	if offset != len(packet) && d.enforceTrailing() {
		return ErrTrailingBytes
	}
	return nil
}

func (d *Decoder) enforceTrailing() bool {
	return d.config.Strict || !d.config.IgnoreTrailing
}

// validateFlags enforces RFC 4795 section 2.1.1 header constraints.
func validateFlags(header Header, config Config) error {
	flags := uint16(header.Flags)

	if flags&FlagT != 0 && (config.Strict || !config.AllowTentative) {
		return ErrIllegalTentative
	}

	if flags&(opcodeMask|reservedZ) != 0 &&
		(config.Strict || !config.AllowReserved) {
		return ErrReservedSet
	}

	if !header.Flags.IsResponse() {
		if flags&rcodeMask != 0 && (config.Strict || !config.AllowReserved) {
			return ErrQueryRCode
		}
		if flags&(FlagC|FlagTC) != 0 &&
			(config.Strict || !config.AllowQuestionFlags) {
			return ErrQueryFlag
		}
	}
	return nil
}

// validateCounts rejects contradictory section counts. LLMNR carries at most
// one question and no authority records; queries carry no answers.
func validateCounts(header Header, config Config) error {
	if header.QDCount > 1 &&
		(config.Strict || !config.AllowMultipleQuestions) {
		return ErrContradictoryCount
	}
	if header.NSCount != 0 && (config.Strict || !config.AllowAuthority) {
		return ErrContradictoryCount
	}
	if !header.Flags.IsResponse() && header.ANCount != 0 &&
		(config.Strict || !config.AllowQueryAnswers) {
		return ErrContradictoryCount
	}
	return nil
}

// growSections pre-sizes backing slices from declared counts using bounds
// derived from packet length, so malicious counts cannot force a huge
// allocation or integer overflow.
func growSections(msg *Message, header Header, packetLen int) error {
	questionCap, recordCap, err := sectionCapacity(header, packetLen)
	if err != nil {
		return err
	}
	if cap(msg.questionBacking) < questionCap {
		msg.questionBacking = make([]Question, 0, questionCap)
	}
	if cap(msg.recordBacking) < recordCap {
		msg.recordBacking = make([]ResourceRecord, 0, recordCap)
	}
	msg.Questions = msg.questionBacking[:0]
	msg.recordBacking = msg.recordBacking[:0]
	msg.Answers = nil
	msg.Authority = nil
	msg.Additional = nil
	return nil
}

func sectionCapacity(header Header, packetLen int) (int, int, error) {
	totalRecords, overflow := addCounts(header.ANCount, header.NSCount, header.ARCount)
	if overflow {
		return 0, 0, ErrCountOverflow
	}

	// A question occupies at least five octets and a record eleven.
	maxQuestions := (packetLen - HeaderLen) / 5
	maxRecords := (packetLen - HeaderLen) / 11

	questionCap := int(header.QDCount)
	if questionCap > maxQuestions {
		questionCap = maxQuestions
	}
	recordCap := totalRecords
	if recordCap > maxRecords {
		recordCap = maxRecords
	}
	if questionCap < 0 || recordCap < 0 {
		return 0, 0, ErrCountOverflow
	}
	return questionCap, recordCap, nil
}

func addCounts(values ...uint16) (int, bool) {
	total := 0
	for _, value := range values {
		total += int(value)
		if total > 1<<20 {
			return 0, true
		}
	}
	return total, false
}
