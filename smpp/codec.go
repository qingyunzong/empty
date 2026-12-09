package smpp

import (
	"encoding/binary"
	"fmt"
)

// DecodePDU validates and decodes one complete frame. The returned PDU keeps
// Raw and TLV value slices aliasing frame; callers that retain a PDU after
// reusing frame must clone the relevant byte slices. Message string fields are
// copied Go strings.
//
// DecodePDU is safe for concurrent use because it has no mutable package state.
func DecodePDU(frame []byte) (*PDU, error) {
	header, err := ParseHeader(frame)
	if err != nil {
		return nil, err
	}
	if uint32(len(frame)) != header.CommandLength {
		return nil, fmt.Errorf("%w: header=%d buffer=%d",
			ErrLengthMismatch, header.CommandLength, len(frame))
	}

	pdu := &PDU{
		Header: header,
		Raw:    frame,
		Body:   frame[HeaderSize:],
	}
	if header.CommandID == CommandSubmitSM || header.CommandID == CommandDeliverSM {
		message, err := parseMessage(header.CommandID, frame[HeaderSize:])
		if err != nil {
			return nil, err
		}
		pdu.Message = message
		pdu.TLVs = message.TLVs
	}
	return pdu, nil
}

// EncodePDU serializes pdu. When Message is set, its strict SubmitSM/DeliverSM
// layout is encoded. Otherwise Body is used as the complete PDU body. The
// Header length field is computed and overwritten in the output.
func EncodePDU(pdu *PDU) ([]byte, error) {
	if pdu == nil {
		return nil, ErrNilPDU
	}

	var body []byte
	var err error
	switch {
	case pdu.Message != nil:
		if pdu.Header.CommandID != CommandSubmitSM && pdu.Header.CommandID != CommandDeliverSM &&
			pdu.Message.CommandID != CommandSubmitSM && pdu.Message.CommandID != CommandDeliverSM {
			return nil, fmt.Errorf("smpp: Message requires command_id submit_sm or deliver_sm")
		}
		body, err = encodeMessageBody(pdu.Message)
		if err != nil {
			return nil, err
		}
	case pdu.Body != nil:
		body = pdu.Body
	default:
		body = nil
	}

	commandID := pdu.Header.CommandID
	if pdu.Message != nil {
		messageCommand := pdu.Message.CommandID
		switch messageCommand {
		case CommandSubmitSM, CommandDeliverSM:
			if commandID == 0 {
				commandID = messageCommand
			} else if commandID != messageCommand {
				return nil, fmt.Errorf("smpp: header command_id %s does not match message command_id %s",
					commandID, messageCommand)
			}
		case 0:
			if commandID != CommandSubmitSM && commandID != CommandDeliverSM {
				return nil, fmt.Errorf("smpp: Message requires command_id submit_sm or deliver_sm")
			}
		default:
			return nil, fmt.Errorf("smpp: Message requires command_id submit_sm or deliver_sm, got %s",
				messageCommand)
		}
	}
	totalLength := HeaderSize + len(body)
	if totalLength > MaxFrameSize {
		return nil, fmt.Errorf("%w: encoded length=%d", ErrFrameTooLarge, totalLength)
	}

	frame := make([]byte, totalLength)
	binary.BigEndian.PutUint32(frame[0:4], uint32(totalLength))
	binary.BigEndian.PutUint32(frame[4:8], uint32(commandID))
	binary.BigEndian.PutUint32(frame[8:12], pdu.Header.CommandStatus)
	binary.BigEndian.PutUint32(frame[12:16], pdu.Header.SequenceNumber)
	copy(frame[HeaderSize:], body)
	return frame, nil
}

// EncodeMessage encodes a SubmitSM or DeliverSM request with status zero and
// the supplied sequence number.
func EncodeMessage(message *Message, sequenceNumber uint32) ([]byte, error) {
	if message == nil {
		return nil, ErrNilMessage
	}
	return EncodePDU(&PDU{
		Header: Header{
			CommandID:      message.CommandID,
			SequenceNumber: sequenceNumber,
		},
		Message: message,
	})
}

// CloneTLVs returns a copy of tlvs and all TLV values.
func CloneTLVs(tlvs []TLV) []TLV {
	if tlvs == nil {
		return nil
	}
	cloned := make([]TLV, len(tlvs))
	for i, tlv := range tlvs {
		cloned[i].Tag = tlv.Tag
		if tlv.Value != nil {
			cloned[i].Value = append(make([]byte, 0, len(tlv.Value)), tlv.Value...)
		}
	}
	return cloned
}
