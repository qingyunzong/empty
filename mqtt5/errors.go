package mqtt5

import "errors"

// Code identifies the precise protocol-level failure detected while
// decoding or validating an MQTT 5.0 packet. Every Code carries the MQTT
// Reason Code a broker should return on the wire.
type Code uint8

const (
	// CodeNone is returned for nil errors.
	CodeNone Code = iota

	CodeTruncated           // not enough bytes; caller may feed more data
	CodeFiveByteVBI         // a variable byte integer used a 5th continuation byte
	CodeNonMinimalVBI       // variable byte integer was not minimally encoded
	CodeBadPacketType       // reserved/unknown control packet type (0 or 16)
	CodeBadFixedHeaderFlags // reserved fixed-header flags do not match the packet type
	CodePacketTooLarge      // remaining length exceeds the configured limit
	CodeBadProtocolName     // CONNECT protocol name is not "MQTT"
	CodeBadProtocolLevel    // CONNECT protocol level is not 5
	CodeBadConnectFlags     // reserved/contradictory CONNECT flag combination
	CodeBadUTF8             // string is not well-formed UTF-8
	CodeNullInString        // string contains U+0000
	CodeSurrogateInString   // string contains a UTF-16 surrogate code point
	CodeBadQoS              // QoS value 3 or contradictory QoS/flag usage
	CodeDupOnQoS0           // PUBLISH DUP flag set while QoS is 0
	CodeEmptyTopic          // PUBLISH topic name is empty without topic alias
	CodeWildcardTopic       // PUBLISH topic name contains a wildcard character
	CodeZeroPacketID        // a packet requiring a non-zero packet identifier used 0
	CodeBadSubscribeOptions // SUBSCRIBE option byte uses reserved bits/values
	CodeBadRetainHandling   // SUBSCRIBE retain handling value is reserved (3)
	CodeEmptySubscribeList  // SUBSCRIBE contains no topic filters
	CodeBadReasonCode       // reason code is not defined for this packet type
	CodeBadAckFlags         // CONNACK ACK flags contain reserved non-zero bits
	CodePropertyLength      // property length exceeds the remaining packet frame
	CodeUnknownProperty     // property identifier is unknown/reserved
	CodePropertyNotAllowed  // property is not permitted on this packet
	CodeDuplicateProperty   // single-valued property appears more than once
	CodeBadPropertyValue    // property value is outside its legal range
	CodeBadBinaryLength     // length prefix is inconsistent with the frame
	CodeTrailingData        // unconsumed bytes remain after decoding the packet
	CodeInvalidPacket       // generic structural validation failure
)

var codeNames = [...]string{
	CodeNone:                "None",
	CodeTruncated:           "Truncated",
	CodeFiveByteVBI:         "FiveByteVBI",
	CodeNonMinimalVBI:       "NonMinimalVBI",
	CodeBadPacketType:       "BadPacketType",
	CodeBadFixedHeaderFlags: "BadFixedHeaderFlags",
	CodePacketTooLarge:      "PacketTooLarge",
	CodeBadProtocolName:     "BadProtocolName",
	CodeBadProtocolLevel:    "BadProtocolLevel",
	CodeBadConnectFlags:     "BadConnectFlags",
	CodeBadUTF8:             "BadUTF8",
	CodeNullInString:        "NullInString",
	CodeSurrogateInString:   "SurrogateInString",
	CodeBadQoS:              "BadQoS",
	CodeDupOnQoS0:           "DupOnQoS0",
	CodeEmptyTopic:          "EmptyTopic",
	CodeWildcardTopic:       "WildcardTopic",
	CodeZeroPacketID:        "ZeroPacketID",
	CodeBadSubscribeOptions: "BadSubscribeOptions",
	CodeBadRetainHandling:   "BadRetainHandling",
	CodeEmptySubscribeList:  "EmptySubscribeList",
	CodeBadReasonCode:       "BadReasonCode",
	CodeBadAckFlags:         "BadAckFlags",
	CodePropertyLength:      "PropertyLength",
	CodeUnknownProperty:     "UnknownProperty",
	CodePropertyNotAllowed:  "PropertyNotAllowed",
	CodeDuplicateProperty:   "DuplicateProperty",
	CodeBadPropertyValue:    "BadPropertyValue",
	CodeBadBinaryLength:     "BadBinaryLength",
	CodeTrailingData:        "TrailingData",
	CodeInvalidPacket:       "InvalidPacket",
}

// String renders the internal error code name.
func (c Code) String() string {
	if int(c) >= len(codeNames) || codeNames[c] == "" {
		return "InvalidPacket"
	}
	return codeNames[c]
}

// reason maps each internal Code to the MQTT 5.0 reason code a broker
// returns on the wire (DISCONNECT/CONNACK/...).
var reasonByCode = [...]ReasonCode{
	CodeNone:                ReasonSuccess,
	CodeTruncated:           ReasonMalformedPacket,
	CodeFiveByteVBI:         ReasonMalformedPacket,
	CodeNonMinimalVBI:       ReasonMalformedPacket,
	CodeBadPacketType:       ReasonMalformedPacket,
	CodeBadFixedHeaderFlags: ReasonMalformedPacket,
	CodePacketTooLarge:      ReasonPacketTooLarge,
	CodeBadProtocolName:     ReasonUnsupportedProtocolVersion,
	CodeBadProtocolLevel:    ReasonUnsupportedProtocolVersion,
	CodeBadConnectFlags:     ReasonMalformedPacket,
	CodeBadUTF8:             ReasonMalformedPacket,
	CodeNullInString:        ReasonMalformedPacket,
	CodeSurrogateInString:   ReasonMalformedPacket,
	CodeBadQoS:              ReasonProtocolError,
	CodeDupOnQoS0:           ReasonProtocolError,
	CodeEmptyTopic:          ReasonMalformedPacket,
	CodeWildcardTopic:       ReasonMalformedPacket,
	CodeZeroPacketID:        ReasonProtocolError,
	CodeBadSubscribeOptions: ReasonMalformedPacket,
	CodeBadRetainHandling:   ReasonProtocolError,
	CodeEmptySubscribeList:  ReasonMalformedPacket,
	CodeBadReasonCode:       ReasonProtocolError,
	CodeBadAckFlags:         ReasonMalformedPacket,
	CodePropertyLength:      ReasonMalformedPacket,
	CodeUnknownProperty:     ReasonMalformedPacket,
	CodePropertyNotAllowed:  ReasonMalformedPacket,
	CodeDuplicateProperty:   ReasonProtocolError,
	CodeBadPropertyValue:    ReasonProtocolError,
	CodeBadBinaryLength:     ReasonMalformedPacket,
	CodeTrailingData:        ReasonMalformedPacket,
	CodeInvalidPacket:       ReasonMalformedPacket,
}

// Error is returned for every decode/encode failure. It exposes both the
// precise internal Code and the MQTT 5.0 Reason Code.
type Error struct {
	Code   Code
	Reason ReasonCode
	msg    string
}

func (e *Error) Error() string {
	if e == nil {
		return "<nil>"
	}
	return "mqtt5: " + e.msg
}

func newError(code Code, msg string) *Error {
	return &Error{Code: code, Reason: reasonByCode[code], msg: msg}
}

// ErrorCode extracts the precise Code from any error returned by this
// package. It returns CodeNone for nil and CodeInvalidPacket for errors
// that did not originate here.
func ErrorCode(err error) Code {
	if err == nil {
		return CodeNone
	}
	var pe *Error
	if errors.As(err, &pe) {
		return pe.Code
	}
	return CodeInvalidPacket
}

// Sentinel errors for idiomatic errors.Is checks.
var (
	ErrTruncated           = newError(CodeTruncated, "packet truncated, more input needed")
	ErrFiveByteVBI         = newError(CodeFiveByteVBI, "variable byte integer illegally uses 5 bytes")
	ErrNonMinimalVBI       = newError(CodeNonMinimalVBI, "variable byte integer is not minimally encoded")
	ErrBadPacketType       = newError(CodeBadPacketType, "reserved control packet type")
	ErrBadFixedHeaderFlags = newError(CodeBadFixedHeaderFlags, "invalid fixed header flags")
	ErrPacketTooLarge      = newError(CodePacketTooLarge, "packet larger than configured maximum")
	ErrBadUTF8             = newError(CodeBadUTF8, "malformed UTF-8 string")
	ErrNullInString        = newError(CodeNullInString, "string contains U+0000")
	ErrSurrogateInString   = newError(CodeSurrogateInString, "string contains UTF-16 surrogate")
	ErrDuplicateProperty   = newError(CodeDuplicateProperty, "duplicate single-valued property")
	ErrPropertyLength      = newError(CodePropertyLength, "property length exceeds remaining frame")
	ErrBadQoS              = newError(CodeBadQoS, "invalid or contradictory QoS")
	ErrZeroPacketID        = newError(CodeZeroPacketID, "packet identifier must be non-zero")
	ErrTrailingData        = newError(CodeTrailingData, "unconsumed bytes after packet body")
	ErrDupOnQoS0           = newError(CodeDupOnQoS0, "DUP flag must be 0 when QoS is 0")
	ErrBadProtocolName     = newError(CodeBadProtocolName, "protocol name must be MQTT")
	ErrBadProtocolLevel    = newError(CodeBadProtocolLevel, "protocol level must be 5")
	ErrBadAckFlags         = newError(CodeBadAckFlags, "reserved CONNACK flag bits must be 0")
	ErrEmptyTopic          = newError(CodeEmptyTopic, "PUBLISH topic name must not be empty")
	ErrWildcardTopic       = newError(CodeWildcardTopic, "PUBLISH topic name must not contain wildcards")
)

// wrap annotates a package error with context without hiding errors.As.
func wrap(err error, ctx string) error {
	if err == nil {
		return nil
	}
	var pe *Error
	if errors.As(err, &pe) {
		return &Error{Code: pe.Code, Reason: pe.Reason, msg: ctx + ": " + pe.msg}
	}
	return err
}
