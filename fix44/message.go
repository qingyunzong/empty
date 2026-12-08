package fix44

import "strconv"

// Field is one FIX tag-value pair. Value may contain 0x01 only for a
// length-delimited binary value such as tag 96.
type Field struct {
	// Tag is the numeric FIX tag.
	Tag int

	// Value is the exact field value without the trailing SOH.
	Value []byte
}

// String returns the field value as a string.
func (f Field) String() string {
	return string(f.Value)
}

// Message is a decoded or editable FIX 4.4 message.
//
// Fields contains the body fields between tag 9 and tag 10 in wire order.
// For a decoded message, Field values and Raw share the same owned byte array.
type Message struct {
	// BeginString is tag 8, normally FIX.4.4. It is empty only when
	// decoding with WithAllowMissingBeginString and the prefix was absent.
	BeginString string

	// BodyLength is the validated tag 9 value.
	BodyLength int

	// Checksum is the validated tag 10 value in the range 0..255.
	Checksum int

	// Fields contains body fields in their original order, including 95/96.
	Fields []Field

	// Raw is the complete accepted wire frame owned by this Message.
	Raw []byte
}

// NewMessage creates a FIX 4.4 message with the required MsgType (tag 35).
func NewMessage(msgType string) *Message {
	return &Message{
		BeginString: BeginStringFIX44,
		Fields: []Field{
			{Tag: 35, Value: []byte(msgType)},
		},
	}
}

// AddString appends a textual field and returns the message for chaining.
func (m *Message) AddString(tag int, value string) *Message {
	m.Fields = append(m.Fields, Field{Tag: tag, Value: []byte(value)})
	return m
}

// AddBytes appends a field with an owned copy of value.
func (m *Message) AddBytes(tag int, value []byte) *Message {
	copied := make([]byte, len(value))
	copy(copied, value)
	m.Fields = append(m.Fields, Field{Tag: tag, Value: copied})
	return m
}

// AddInt appends a decimal integer field.
func (m *Message) AddInt(tag, value int) *Message {
	return m.AddString(tag, strconv.Itoa(value))
}

// AddRawData appends the adjacent tag 95 length and tag 96 binary data pair.
// data may contain SOH and other arbitrary bytes.
func (m *Message) AddRawData(data []byte) *Message {
	m.AddInt(95, len(data))
	m.AddBytes(96, data)
	return m
}

// Get returns the first field with tag and its value.
func (m *Message) Get(tag int) ([]byte, bool) {
	if m == nil {
		return nil, false
	}
	for i := range m.Fields {
		if m.Fields[i].Tag == tag {
			return m.Fields[i].Value, true
		}
	}
	return nil, false
}

// GetString returns the first field with tag as a string.
func (m *Message) GetString(tag int) (string, bool) {
	value, ok := m.Get(tag)
	return string(value), ok
}

// GetInt parses the first field with tag as a decimal integer.
func (m *Message) GetInt(tag int) (int, error) {
	value, ok := m.Get(tag)
	if !ok {
		return 0, protocolError(CodeInvalidField, -1, tag, "tag not present")
	}
	parsed, err := strconv.Atoi(string(value))
	if err != nil {
		return 0, protocolError(CodeInvalidField, -1, tag, "invalid integer: "+err.Error())
	}
	return parsed, nil
}

// GetAll returns all values for tag, which is useful for repeating groups.
func (m *Message) GetAll(tag int) [][]byte {
	if m == nil {
		return nil
	}
	var values [][]byte
	for i := range m.Fields {
		if m.Fields[i].Tag == tag {
			values = append(values, m.Fields[i].Value)
		}
	}
	return values
}

// MsgType returns tag 35.
func (m *Message) MsgType() (string, bool) {
	return m.GetString(35)
}

// Clone returns a deep copy. The original and clone do not share field bytes.
func (m *Message) Clone() *Message {
	if m == nil {
		return nil
	}
	clone := *m
	if m.Raw != nil {
		clone.Raw = append(make([]byte, 0, len(m.Raw)), m.Raw...)
	}
	clone.Fields = make([]Field, len(m.Fields))
	for i := range m.Fields {
		clone.Fields[i].Tag = m.Fields[i].Tag
		if m.Fields[i].Value != nil {
			clone.Fields[i].Value = append(make([]byte, 0, len(m.Fields[i].Value)), m.Fields[i].Value...)
		}
	}
	return &clone
}
