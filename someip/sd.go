package someip

import (
	"encoding/binary"
	"errors"
)

// SD entry and option layout constants.
const (
	sdHeaderSize = 12 // Flags(1) + reserved(3) + EntriesLength(4) + OptionsLength(4)
	entrySize    = 16
)

// SD entry types defined by the SOME/IP-SD specification.
const (
	EntryFindService            byte = 0x00
	EntryOfferService           byte = 0x01
	EntrySubscribeEventgroup    byte = 0x06
	EntrySubscribeEventgroupAck byte = 0x07
)

// SD option types defined by the SOME/IP-SD specification.
const (
	OptionLoadBalancing  byte = 0x02
	OptionConfiguration  byte = 0x01
	OptionIPv4Endpoint   byte = 0x04
	OptionIPv6Endpoint   byte = 0x06
	OptionIPv4Multicast  byte = 0x14
	OptionIPv4SDEndpoint byte = 0x24
	OptionIPv6Multicast  byte = 0x16
	OptionIPv6SDEndpoint byte = 0x26
)

var (
	// ErrNotSD means a message lacks the fixed SOME/IP-SD identifiers.
	ErrNotSD = errors.New("someip: not a SOME/IP-SD message")
	// ErrSDHeader means the SD payload is smaller than its 12-byte header.
	ErrSDHeader = errors.New("someip: SD payload shorter than 12 bytes")
	// ErrSDFlags means a reserved bit inside the SD flags byte is set.
	ErrSDFlags = errors.New("someip: reserved SD flag bits are non-zero")
	// ErrSDLength means the Entries/Options length fields overrun the
	// payload or are misaligned.
	ErrSDLength = errors.New("someip: SD entries/options length invalid")
	// ErrSDTrailing means payload bytes remain after entries and options.
	ErrSDTrailing = errors.New("someip: SD payload has trailing bytes")
	// ErrEntryType means an entry type byte is not a known enumeration.
	ErrEntryType = errors.New("someip: invalid SD entry type")
	// ErrOptionRun means an entry references option slots outside the
	// options array or uses inconsistent index/count pairs.
	ErrOptionRun = errors.New("someip: entry option run out of bounds")
	// ErrOptionLength means an option header overruns the options array or
	// declares a zero-length body.
	ErrOptionLength = errors.New("someip: SD option length invalid")
)

var validEntryType = [256]bool{
	EntryFindService: true, EntryOfferService: true,
	EntrySubscribeEventgroup: true, EntrySubscribeEventgroupAck: true,
}

// Entry is a 16-byte SOME/IP-SD entry.
//
// Type 0x00/0x01 carry ServiceID, InstanceID, MajorVersion and TTL with the
// minor version in MinorID. Type 0x06/0x07 carry an eventgroup identifier in
// the low 16 bits of that same field.
type Entry struct {
	Type         byte
	Index1       byte
	NumOptions1  byte
	Index2       byte
	NumOptions2  byte
	ServiceID    uint16
	InstanceID   uint16
	MajorVersion byte
	TTL          uint32
	MinorID      uint32
}

// Option is a raw SOME/IP-SD option. Length is the Length field value
// (excluding the 4-byte option header); Body holds exactly those bytes.
type Option struct {
	Type   byte
	Length uint16
	Body   []byte
}

// SDMessage is a parsed SOME/IP-SD payload.
type SDMessage struct {
	Flags   byte
	Entries []Entry
	Options []Option
}

// Reboot reports the state of the Reboot flag.
func (s *SDMessage) Reboot() bool { return s.Flags&SDFlagReboot != 0 }

// Unicast reports the state of the Unicast flag.
func (s *SDMessage) Unicast() bool { return s.Flags&SDFlagUnicast != 0 }

// ParseSD strictly parses the Service Discovery payload carried by m. All
// entry-to-option cross references are validated against the actual options
// array before the function returns.
func ParseSD(m *Message) (*SDMessage, error) {
	if !m.IsSD() {
		return nil, ErrNotSD
	}
	payload := m.Payload
	if len(payload) < sdHeaderSize {
		return nil, ErrSDHeader
	}
	flags := payload[0]
	if flags&^(SDFlagReboot|SDFlagUnicast) != 0 {
		return nil, ErrSDFlags
	}
	entriesLen := binary.BigEndian.Uint32(payload[4:8])
	optionsLen := binary.BigEndian.Uint32(payload[8:12])

	// Overflow-safe check that both arrays fit inside one payload.
	total := uint64(sdHeaderSize) + uint64(entriesLen) + uint64(optionsLen)
	if total != uint64(len(payload)) {
		return nil, ErrSDLength
	}
	if entriesLen%entrySize != 0 {
		return nil, ErrSDLength
	}
	entriesEnd := sdHeaderSize + entriesLen
	optionsEnd := uint64(entriesEnd) + uint64(optionsLen)

	options, err := parseOptions(payload[entriesEnd:optionsEnd])
	if err != nil {
		return nil, err
	}

	entryCount := entriesLen / entrySize
	entries := make([]Entry, entryCount)
	optionCount := uint32(len(options))
	for i := uint32(0); i < entryCount; i++ {
		off := sdHeaderSize + i*entrySize
		entry := parseEntry(payload[off : off+entrySize])
		if !validEntryType[entry.Type] {
			return nil, ErrEntryType
		}
		if err := validateOptionRun(entry.Index1, entry.NumOptions1, optionCount); err != nil {
			return nil, err
		}
		if err := validateOptionRun(entry.Index2, entry.NumOptions2, optionCount); err != nil {
			return nil, err
		}
		entries[i] = entry
	}

	return &SDMessage{Flags: flags, Entries: entries, Options: options}, nil
}

func parseEntry(b []byte) Entry {
	return Entry{
		Type:         b[0],
		Index1:       b[1],
		NumOptions1:  b[2],
		Index2:       b[3],
		ServiceID:    binary.BigEndian.Uint16(b[4:6]),
		InstanceID:   binary.BigEndian.Uint16(b[6:8]),
		MajorVersion: b[8],
		TTL:          uint32(b[9])<<16 | uint32(b[10])<<8 | uint32(b[11]),
		MinorID:      binary.BigEndian.Uint32(b[12:16]),
	}
}

// validateOptionRun enforces the SOME/IP-SD rule that an option run is either
// empty (count == 0, index must then be 0) or a valid half-open interval
// [index, index+count) inside the options array.
func validateOptionRun(index, count byte, optionCount uint32) error {
	if count == 0 {
		if index != 0 {
			return ErrOptionRun
		}
		return nil
	}
	start := uint32(index)
	end := start + uint32(count)
	if end < start || end > optionCount {
		return ErrOptionRun
	}
	return nil
}

func parseOptions(b []byte) ([]Option, error) {
	options := make([]Option, 0, len(b)/8)
	for len(b) > 0 {
		if len(b) < 4 {
			return nil, ErrOptionLength
		}
		length := binary.BigEndian.Uint16(b[2:4])
		if length == 0 {
			return nil, ErrOptionLength
		}
		// uint16 arithmetic cannot overflow an int on 64-bit platforms, but
		// compare explicitly to keep the bound provable on every platform.
		if uint64(length)+4 > uint64(len(b)) {
			return nil, ErrOptionLength
		}
		options = append(options, Option{
			Type:   b[1],
			Length: length,
			Body:   b[4 : 4+length],
		})
		b = b[4+length:]
	}
	return options, nil
}

// AppendBinary appends the wire encoding of the SD payload to dst. The
// enclosing SOME/IP message identity and length are the caller's
// responsibility (see SDMessage.Message).
func (s *SDMessage) AppendBinary(dst []byte) []byte {
	off := len(dst)
	entriesLen := uint32(len(s.Entries) * entrySize)
	var optionsLen uint32
	for _, opt := range s.Options {
		optionsLen += uint32(opt.Length) + 4
	}
	out := append(dst, make([]byte, sdHeaderSize+int(entriesLen)+int(optionsLen))...)
	out[off] = s.Flags
	binary.BigEndian.PutUint32(out[off+4:], entriesLen)
	binary.BigEndian.PutUint32(out[off+8:], optionsLen)

	pos := off + sdHeaderSize
	for _, e := range s.Entries {
		b := out[pos : pos+entrySize]
		b[0] = e.Type
		b[1] = e.Index1
		b[2] = e.NumOptions1
		b[3] = e.Index2
		binary.BigEndian.PutUint16(b[4:6], e.ServiceID)
		binary.BigEndian.PutUint16(b[6:8], e.InstanceID)
		b[8] = e.MajorVersion
		b[9] = byte(e.TTL >> 16)
		b[10] = byte(e.TTL >> 8)
		b[11] = byte(e.TTL)
		binary.BigEndian.PutUint32(b[12:16], e.MinorID)
		pos += entrySize
	}
	for _, opt := range s.Options {
		out[pos+1] = opt.Type
		binary.BigEndian.PutUint16(out[pos+2:pos+4], opt.Length)
		copy(out[pos+4:], opt.Body)
		pos += 4 + int(opt.Length)
	}
	return out
}

// Message builds the enclosing SOME/IP message for the SD payload with the
// mandatory fixed identifiers, protocol version 1 and message type
// notification (0x02). The Length field is computed during encoding.
func (s *SDMessage) Message() *Message {
	payload := s.AppendBinary(make([]byte, 0, sdHeaderSize+len(s.Entries)*entrySize))
	return &Message{
		ServiceID:        SDServiceID,
		MethodID:         SDMethodID,
		ClientID:         SDClientID,
		ProtocolVersion:  ProtocolVersion,
		InterfaceVersion: 1,
		MessageType:      MsgTypeNotification,
		ReturnCode:       0,
		Payload:          payload,
	}
}
