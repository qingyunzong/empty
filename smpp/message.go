package smpp

import (
	"bytes"
	"fmt"
	"strings"
)

// Message is the shared mandatory layout of submit_sm (command ID 0x00000004)
// and deliver_sm (command ID 0x00000005).
type Message struct {
	CommandID             CommandID
	ServiceType           string
	SourceAddressTON      byte
	SourceAddressNPI      byte
	SourceAddress         string
	DestinationAddressTON byte
	DestinationAddressNPI byte
	DestinationAddress    string
	ESMClass              byte
	ProtocolID            byte
	PriorityFlag          byte
	ScheduleDeliveryTime  string
	ValidityPeriod        string
	RegisteredDelivery    byte
	DataCoding            byte
	DefaultMessageID      byte
	ShortMessage          []byte
	TLVs                  []TLV
}

func parseMessage(command CommandID, body []byte) (*Message, error) {
	message := &Message{CommandID: command}
	offset := 0
	var err error

	if message.ServiceType, offset, err = readCString(body, offset, "service_type", MaxServiceTypeLength); err != nil {
		return nil, err
	}
	if offset+2 > len(body) {
		return nil, truncatedField("source_addr_ton/npi", offset, len(body), 2)
	}
	message.SourceAddressTON = body[offset]
	message.SourceAddressNPI = body[offset+1]
	offset += 2

	if message.SourceAddress, offset, err = readCString(body, offset, "source_addr", MaxAddressLength); err != nil {
		return nil, err
	}
	if offset+2 > len(body) {
		return nil, truncatedField("dest_addr_ton/npi", offset, len(body), 2)
	}
	message.DestinationAddressTON = body[offset]
	message.DestinationAddressNPI = body[offset+1]
	offset += 2

	if message.DestinationAddress, offset, err = readCString(body, offset, "destination_addr", MaxAddressLength); err != nil {
		return nil, err
	}
	if offset+3 > len(body) {
		return nil, truncatedField("esm_class/protocol_id/priority_flag", offset, len(body), 3)
	}
	message.ESMClass = body[offset]
	message.ProtocolID = body[offset+1]
	message.PriorityFlag = body[offset+2]
	offset += 3

	if message.ScheduleDeliveryTime, offset, err = readCString(body, offset, "schedule_delivery_time", MaxTimeLength); err != nil {
		return nil, err
	}
	if message.ValidityPeriod, offset, err = readCString(body, offset, "validity_period", MaxTimeLength); err != nil {
		return nil, err
	}
	if offset+4 > len(body) {
		return nil, truncatedField("registered_delivery/data_coding/sm_default_msg_id/sm_length", offset, len(body), 4)
	}
	message.RegisteredDelivery = body[offset]
	message.DataCoding = body[offset+1]
	message.DefaultMessageID = body[offset+2]
	smLength := int(body[offset+3])
	offset += 4

	if smLength > MaxShortMessageLength {
		return nil, fmt.Errorf("%w: sm_length=%d, maximum=%d",
			ErrInvalidShortMessage, smLength, MaxShortMessageLength)
	}
	if offset+smLength > len(body) {
		return nil, fmt.Errorf("%w: sm_length=%d at body offset %d, only %d octets remain",
			ErrTruncatedBody, smLength, offset, len(body)-offset)
	}
	message.ShortMessage = body[offset : offset+smLength]
	offset += smLength

	tlvs, err := ParseTLVs(body[offset:])
	if err != nil {
		return nil, err
	}
	message.TLVs = tlvs

	if _, hasPayload := FindTLV(tlvs, TagMessagePayload); hasPayload && smLength != 0 {
		return nil, fmt.Errorf("%w: sm_length=%d but TLV tag 0x%04x is present; sm_length must be 0",
			ErrPayloadConflict, smLength, TagMessagePayload)
	}
	return message, nil
}

func readCString(body []byte, offset int, field string, maxWireLength int) (string, int, error) {
	if offset >= len(body) {
		return "", offset, fmt.Errorf("smpp: %s: %w at offset %d", field, ErrMissingNUL, offset)
	}
	remaining := body[offset:]
	nul := bytes.IndexByte(remaining, 0)
	if nul < 0 {
		if len(remaining) >= maxWireLength {
			return "", offset, fmt.Errorf("smpp: %s: %w and %w: %d octets without NUL, maximum %d",
				field, ErrStringTooLong, ErrMissingNUL, len(remaining), maxWireLength)
		}
		return "", offset, fmt.Errorf("smpp: %s: %w at offset %d before end of PDU", field, ErrMissingNUL, offset)
	}
	wireLength := nul + 1
	if wireLength > maxWireLength {
		return "", offset, fmt.Errorf("smpp: %s: %w: encoded length=%d including NUL, maximum=%d",
			field, ErrStringTooLong, wireLength, maxWireLength)
	}
	return string(remaining[:nul]), offset + wireLength, nil
}

func truncatedField(field string, offset, bodyLength, needed int) error {
	return fmt.Errorf("smpp: %s: %w at offset %d: need %d octets, body has %d",
		field, ErrTruncatedBody, offset, needed, bodyLength-offset)
}

func encodeMessageBody(message *Message) ([]byte, error) {
	if message == nil {
		return nil, ErrNilMessage
	}
	var body []byte
	var err error

	if body, err = appendCString(body, message.ServiceType, "service_type", MaxServiceTypeLength); err != nil {
		return nil, err
	}
	body = append(body, message.SourceAddressTON, message.SourceAddressNPI)
	if body, err = appendCString(body, message.SourceAddress, "source_addr", MaxAddressLength); err != nil {
		return nil, err
	}
	body = append(body, message.DestinationAddressTON, message.DestinationAddressNPI)
	if body, err = appendCString(body, message.DestinationAddress, "destination_addr", MaxAddressLength); err != nil {
		return nil, err
	}
	body = append(body, message.ESMClass, message.ProtocolID, message.PriorityFlag)
	if body, err = appendCString(body, message.ScheduleDeliveryTime, "schedule_delivery_time", MaxTimeLength); err != nil {
		return nil, err
	}
	if body, err = appendCString(body, message.ValidityPeriod, "validity_period", MaxTimeLength); err != nil {
		return nil, err
	}
	body = append(body, message.RegisteredDelivery, message.DataCoding, message.DefaultMessageID)

	if len(message.ShortMessage) > MaxShortMessageLength {
		return nil, fmt.Errorf("%w: short_message length=%d, maximum=%d",
			ErrInvalidShortMessage, len(message.ShortMessage), MaxShortMessageLength)
	}
	if _, hasPayload := FindTLV(message.TLVs, TagMessagePayload); hasPayload && len(message.ShortMessage) != 0 {
		return nil, fmt.Errorf("%w: short_message has %d octets while message_payload TLV is present",
			ErrPayloadConflict, len(message.ShortMessage))
	}

	body = append(body, byte(len(message.ShortMessage)))
	body = append(body, message.ShortMessage...)
	for _, tlv := range message.TLVs {
		if body, err = AppendTLV(body, tlv); err != nil {
			return nil, err
		}
	}
	if HeaderSize+len(body) > MaxFrameSize {
		return nil, fmt.Errorf("%w: encoded PDU length=%d", ErrFrameTooLarge, HeaderSize+len(body))
	}
	return body, nil
}

func appendCString(dst []byte, value, field string, maxWireLength int) ([]byte, error) {
	if strings.IndexByte(value, 0) >= 0 {
		return nil, fmt.Errorf("smpp: %s: C-Octet string contains an embedded NUL", field)
	}
	if len(value)+1 > maxWireLength {
		return nil, fmt.Errorf("smpp: %s: %w: content length=%d, wire maximum=%d including NUL",
			field, ErrStringTooLong, len(value), maxWireLength)
	}
	dst = append(dst, value...)
	dst = append(dst, 0)
	return dst, nil
}
