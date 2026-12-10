package amqp

// Header section (spec 3.2.1).
type Header struct {
	Durable       bool
	Priority      UByte
	TTL           UInt
	FirstAcquirer bool
	DeliveryCount UInt
}

// NewHeader creates a Header with spec default values.
func NewHeader() *Header {
	return &Header{Priority: 4}
}

func (h *Header) Descriptor() ULong { return DescHeader }

func (h *Header) Fields() ([]any, error) {
	out := []any{h.Durable, h.Priority, nilIfZeroU(h.TTL), h.FirstAcquirer, h.DeliveryCount}
	return trimFields(out), nil
}

func (h *Header) UnmarshalAMQP(list List) error {
	var err error
	if h.Durable, err = fBool(list, 0, "header.durable"); err != nil {
		return err
	}
	if h.Priority, err = fUByte(list, 1, "header.priority"); err != nil {
		return err
	}
	if h.TTL, err = fUInt(list, 2, "header.ttl"); err != nil {
		return err
	}
	if h.FirstAcquirer, err = fBool(list, 3, "header.first-acquirer"); err != nil {
		return err
	}
	h.DeliveryCount, err = fUInt(list, 4, "header.delivery-count")
	return err
}

// DeliveryAnnotations section (spec 3.2.2).
type DeliveryAnnotations struct{ Content Map }

// NewDeliveryAnnotations wraps a non-empty annotation map.
func NewDeliveryAnnotations(content Map) *DeliveryAnnotations {
	return &DeliveryAnnotations{Content: content}
}

func (d *DeliveryAnnotations) Descriptor() ULong { return DescDeliveryAnnotations }
func (d *DeliveryAnnotations) Fields() ([]any, error) {
	return []any{mapOrNil(d.Content)}, nil
}
func (d *DeliveryAnnotations) UnmarshalAMQP(list List) error {
	var err error
	d.Content, err = fMap(list, 0, "delivery-annotations")
	return err
}

// MessageAnnotations section (spec 3.2.3).
type MessageAnnotations struct{ Content Map }

// NewMessageAnnotations wraps a non-empty annotation map.
func NewMessageAnnotations(content Map) *MessageAnnotations {
	return &MessageAnnotations{Content: content}
}

func (m *MessageAnnotations) Descriptor() ULong { return DescMessageAnnotations }
func (m *MessageAnnotations) Fields() ([]any, error) {
	return []any{mapOrNil(m.Content)}, nil
}
func (m *MessageAnnotations) UnmarshalAMQP(list List) error {
	var err error
	m.Content, err = fMap(list, 0, "message-annotations")
	return err
}

// Properties section (spec 3.2.4).
type Properties struct {
	MessageID          any
	UserID             Binary
	To                 string
	Subject            string
	ReplyTo            string
	CorrelationID      any
	ContentType        Symbol
	ContentEncoding    Symbol
	AbsoluteExpiryTime Timestamp
	CreationTime       Timestamp
	GroupID            string
	GroupSequence      UInt
	ReplyToGroupID     string
}

// NewProperties creates an empty Properties section.
func NewProperties() *Properties { return &Properties{} }

func (p *Properties) Descriptor() ULong { return DescProperties }

func (p *Properties) Fields() ([]any, error) {
	out := []any{
		p.MessageID,
		nilIfEmptyBinary(p.UserID),
		nilIfEmpty(p.To),
		nilIfEmpty(p.Subject),
		nilIfEmpty(p.ReplyTo),
		p.CorrelationID,
		p.ContentType,
		p.ContentEncoding,
		nilIfZeroTime(p.AbsoluteExpiryTime),
		nilIfZeroTime(p.CreationTime),
		nilIfEmpty(p.GroupID),
		nilIfZeroU(p.GroupSequence),
		nilIfEmpty(p.ReplyToGroupID),
	}
	return trimFields(out), nil
}

func (p *Properties) UnmarshalAMQP(list List) error {
	v, ok := fieldAt(list, 0)
	if ok {
		p.MessageID = v
	} else {
		p.MessageID = nil
	}
	var err error
	if p.UserID, err = fBinary(list, 1, "properties.user-id"); err != nil {
		return err
	}
	if p.To, err = fString(list, 2, "properties.to"); err != nil {
		return err
	}
	if p.Subject, err = fString(list, 3, "properties.subject"); err != nil {
		return err
	}
	if p.ReplyTo, err = fString(list, 4, "properties.reply-to"); err != nil {
		return err
	}
	if cv, present := fieldAt(list, 5); present {
		p.CorrelationID = cv
	} else {
		p.CorrelationID = nil
	}
	if p.ContentType, err = fSymbol(list, 6, "properties.content-type"); err != nil {
		return err
	}
	if p.ContentEncoding, err = fSymbol(list, 7, "properties.content-encoding"); err != nil {
		return err
	}
	if p.AbsoluteExpiryTime, err = fTimestamp(list, 8, "properties.absolute-expiry-time"); err != nil {
		return err
	}
	if p.CreationTime, err = fTimestamp(list, 9, "properties.creation-time"); err != nil {
		return err
	}
	if p.GroupID, err = fString(list, 10, "properties.group-id"); err != nil {
		return err
	}
	if p.GroupSequence, err = fUInt(list, 11, "properties.group-sequence"); err != nil {
		return err
	}
	p.ReplyToGroupID, err = fString(list, 12, "properties.reply-to-group-id")
	return err
}

// ApplicationProperties section (spec 3.2.5). Keys are always strings.
type ApplicationProperties struct{ Content Map }

// NewApplicationProperties builds the section from interleaved string-keyed
// key/value arguments.
func NewApplicationProperties(kv ...any) (*ApplicationProperties, error) {
	m, err := NewMap(kv...)
	if err != nil {
		return nil, err
	}
	for _, p := range m {
		if _, ok := p.Key.(string); !ok {
			return nil, codecError("application-properties keys must be strings")
		}
	}
	return &ApplicationProperties{Content: m}, nil
}

func (a *ApplicationProperties) Descriptor() ULong { return DescApplicationProperties }
func (a *ApplicationProperties) Fields() ([]any, error) {
	return []any{mapOrNil(a.Content)}, nil
}
func (a *ApplicationProperties) UnmarshalAMQP(list List) error {
	m, err := fMap(list, 0, "application-properties")
	if err != nil {
		return err
	}
	for _, p := range m {
		if _, ok := p.Key.(string); !ok {
			return codecError("application-properties keys must be strings, got %T", p.Key)
		}
	}
	a.Content = m
	return nil
}

// Data section (spec 3.2.6).
type Data struct{ Bytes Binary }

// NewData wraps opaque payload bytes.
func NewData(b []byte) *Data { return &Data{Bytes: Binary(b)} }

func (d *Data) Descriptor() ULong { return DescData }
func (d *Data) Fields() ([]any, error) {
	return []any{d.Bytes}, nil
}
func (d *Data) UnmarshalAMQP(list List) error {
	var err error
	d.Bytes, err = fBinary(list, 0, "data")
	return err
}

// AmqpSequence section (spec 3.2.7).
type AmqpSequence struct{ Items List }

// NewAmqpSequence wraps a value list.
func NewAmqpSequence(items List) *AmqpSequence { return &AmqpSequence{Items: items} }

func (a *AmqpSequence) Descriptor() ULong { return DescAmqpSequence }
func (a *AmqpSequence) Fields() ([]any, error) {
	return []any{a.Items}, nil
}
func (a *AmqpSequence) UnmarshalAMQP(list List) error {
	var err error
	a.Items, err = fList(list, 0, "amqp-sequence")
	return err
}

// AmqpValue section (spec 3.2.8).
type AmqpValue struct{ Value any }

// NewAmqpValue wraps any AMQP value.
func NewAmqpValue(v any) *AmqpValue { return &AmqpValue{Value: v} }

func (a *AmqpValue) Descriptor() ULong { return DescAmqpValue }
func (a *AmqpValue) Fields() ([]any, error) {
	return []any{a.Value}, nil
}
func (a *AmqpValue) UnmarshalAMQP(list List) error {
	if len(list) == 0 {
		return codecError("amqp-value requires one field")
	}
	a.Value = list[0]
	return nil
}

// Footer section (spec 3.2.9).
type Footer struct{ Content Map }

// NewFooter wraps the footer annotation map.
func NewFooter(content Map) *Footer { return &Footer{Content: content} }

func (f *Footer) Descriptor() ULong { return DescFooter }
func (f *Footer) Fields() ([]any, error) {
	return []any{mapOrNil(f.Content)}, nil
}
func (f *Footer) UnmarshalAMQP(list List) error {
	var err error
	f.Content, err = fMap(list, 0, "footer")
	return err
}

func nilIfZeroTime(t Timestamp) any {
	if timeIsZero(t) {
		return nil
	}
	return t
}
