// Package smpp implements bounded streaming encoding and decoding for the
// binary PDU framing used by SMPP v3.4 and SMPP v5.0.
//
// The package has no third-party dependencies. DecodePDU is a stateless,
// goroutine-safe parser for one complete frame. Decoder reads a TCP-like
// io.Reader incrementally, while IncrementalDecoder accepts arbitrarily
// segmented byte chunks and preserves the same frame boundaries.
package smpp

import (
	"encoding/binary"
	"errors"
	"fmt"
)

const (
	// HeaderSize is the fixed SMPP PDU header size in octets.
	HeaderSize = 16

	// MaxFrameSize is the largest accepted on-wire PDU, including its header.
	// Every decoder allocation is bounded by this value.
	MaxFrameSize = 4 * 1024 * 1024

	// Protocol field limits are wire octets, including the terminating NUL.
	MaxServiceTypeLength         = 6
	MaxAddressLength             = 21
	MaxTimeLength                = 17
	MaxShortMessageLength        = 254
	MaxTLVValueLength            = 1<<16 - 1
	TagMessagePayload     uint16 = 0x0424

	ProtocolVersion34 byte = 0x34
	ProtocolVersion50 byte = 0x50
)

var (
	ErrShortHeader         = errors.New("smpp: header is shorter than 16 octets")
	ErrInvalidHeaderLength = errors.New("smpp: command_length is less than 16")
	ErrFrameTooLarge       = errors.New("smpp: command_length exceeds the 4 MiB frame limit")
	ErrLengthMismatch      = errors.New("smpp: header command_length does not match the supplied frame")
	ErrTruncatedBody       = errors.New("smpp: PDU body is shorter than declared fields")
	ErrMissingNUL          = errors.New("smpp: C-Octet string lacks its NUL terminator")
	ErrStringTooLong       = errors.New("smpp: C-Octet string exceeds its protocol maximum")
	ErrInvalidShortMessage = errors.New("smpp: sm_length is outside the protocol range")
	ErrTLVTruncated        = errors.New("smpp: Optional TLV header is truncated")
	ErrTLVLength           = errors.New("smpp: Optional TLV length exceeds the remaining PDU")
	ErrPayloadConflict     = errors.New("smpp: sm_length conflicts with the message_payload TLV")
	ErrNilPDU              = errors.New("smpp: PDU is nil")
	ErrNilMessage          = errors.New("smpp: message is nil")
	ErrInvalidWriter       = errors.New("smpp: writer is nil")
)

// CommandID is the big-endian SMPP command_id field.
type CommandID uint32

const (
	CommandGenericNack           CommandID = 0x80000000
	CommandBindReceiver          CommandID = 0x00000001
	CommandBindReceiverResp      CommandID = 0x80000001
	CommandBindTransmitter       CommandID = 0x00000002
	CommandBindTransmitterResp   CommandID = 0x80000002
	CommandQuerySM               CommandID = 0x00000003
	CommandQuerySMResp           CommandID = 0x80000003
	CommandSubmitSM              CommandID = 0x00000004
	CommandSubmitSMResp          CommandID = 0x80000004
	CommandDeliverSM             CommandID = 0x00000005
	CommandDeliverSMResp         CommandID = 0x80000005
	CommandUnbind                CommandID = 0x00000006
	CommandUnbindResp            CommandID = 0x80000006
	CommandReplaceSM             CommandID = 0x00000007
	CommandReplaceSMResp         CommandID = 0x80000007
	CommandCancelSM              CommandID = 0x00000008
	CommandCancelSMResp          CommandID = 0x80000008
	CommandBindTransceiver       CommandID = 0x00000009
	CommandBindTransceiverResp   CommandID = 0x80000009
	CommandOutbind               CommandID = 0x0000000B
	CommandEnquireLink           CommandID = 0x00000015
	CommandEnquireLinkResp       CommandID = 0x80000015
	CommandSubmitMulti           CommandID = 0x00000021
	CommandSubmitMultiResp       CommandID = 0x80000021
	CommandAlertNotification     CommandID = 0x00000102
	CommandAlertNotificationResp CommandID = 0x80000102
	CommandDataSM                CommandID = 0x00000103
	CommandDataSMResp            CommandID = 0x80000103
)

// IsResponse reports whether the command ID has the SMPP response bit set.
func (c CommandID) IsResponse() bool { return c&0x80000000 != 0 }

// String returns the protocol name for known command IDs and a hexadecimal
// representation for vendor or future commands.
func (c CommandID) String() string {
	switch c {
	case CommandGenericNack:
		return "generic_nack"
	case CommandBindReceiver:
		return "bind_receiver"
	case CommandBindReceiverResp:
		return "bind_receiver_resp"
	case CommandBindTransmitter:
		return "bind_transmitter"
	case CommandBindTransmitterResp:
		return "bind_transmitter_resp"
	case CommandQuerySM:
		return "query_sm"
	case CommandQuerySMResp:
		return "query_sm_resp"
	case CommandSubmitSM:
		return "submit_sm"
	case CommandSubmitSMResp:
		return "submit_sm_resp"
	case CommandDeliverSM:
		return "deliver_sm"
	case CommandDeliverSMResp:
		return "deliver_sm_resp"
	case CommandUnbind:
		return "unbind"
	case CommandUnbindResp:
		return "unbind_resp"
	case CommandReplaceSM:
		return "replace_sm"
	case CommandReplaceSMResp:
		return "replace_sm_resp"
	case CommandCancelSM:
		return "cancel_sm"
	case CommandCancelSMResp:
		return "cancel_sm_resp"
	case CommandBindTransceiver:
		return "bind_transceiver"
	case CommandBindTransceiverResp:
		return "bind_transceiver_resp"
	case CommandOutbind:
		return "outbind"
	case CommandEnquireLink:
		return "enquire_link"
	case CommandEnquireLinkResp:
		return "enquire_link_resp"
	case CommandSubmitMulti:
		return "submit_multi"
	case CommandSubmitMultiResp:
		return "submit_multi_resp"
	case CommandAlertNotification:
		return "alert_notification"
	case CommandAlertNotificationResp:
		return "alert_notification_resp"
	case CommandDataSM:
		return "data_sm"
	case CommandDataSMResp:
		return "data_sm_resp"
	default:
		return fmt.Sprintf("command_id(0x%08x)", uint32(c))
	}
}

// Header is the common 16-octet SMPP PDU header.
type Header struct {
	CommandLength  uint32
	CommandID      CommandID
	CommandStatus  uint32
	SequenceNumber uint32
}

// Validate enforces the minimum header length and the bounded frame limit.
func (h Header) Validate() error {
	if h.CommandLength < HeaderSize {
		return fmt.Errorf("%w: command_length=%d", ErrInvalidHeaderLength, h.CommandLength)
	}
	if h.CommandLength > MaxFrameSize {
		return fmt.Errorf("%w: command_length=%d", ErrFrameTooLarge, h.CommandLength)
	}
	return nil
}

// ParseHeader decodes the first 16 octets and validates their length fields.
func ParseHeader(b []byte) (Header, error) {
	if len(b) < HeaderSize {
		return Header{}, fmt.Errorf("%w: received %d octets", ErrShortHeader, len(b))
	}
	h := Header{
		CommandLength:  binary.BigEndian.Uint32(b[0:4]),
		CommandID:      CommandID(binary.BigEndian.Uint32(b[4:8])),
		CommandStatus:  binary.BigEndian.Uint32(b[8:12]),
		SequenceNumber: binary.BigEndian.Uint32(b[12:16]),
	}
	if err := h.Validate(); err != nil {
		return Header{}, err
	}
	return h, nil
}

// TLV is one Optional Parameter Tag-Length-Value entry. Value aliases the
// decoded frame unless the caller explicitly clones it.
type TLV struct {
	Tag   uint16
	Value []byte
}

// PDU is a decoded SMPP frame. For SubmitSM and DeliverSM requests, Message
// contains the strict mandatory-field representation and TLVs.
type PDU struct {
	Header
	Raw     []byte
	Body    []byte
	Message *Message
	TLVs    []TLV
}
