package snmpv3

import (
	"encoding/binary"
	"fmt"
)

// EncodeMessage encodes a complete SNMPv3 message using canonical definite
// BER/DER-style lengths and minimal integer/OID encodings.
func EncodeMessage(message *Message) ([]byte, error) {
	if message == nil {
		return nil, ErrNilMessage
	}
	if message.Version != 3 {
		return nil, fmt.Errorf("%w: %d", ErrUnsupportedVersion, message.Version)
	}
	if message.GlobalData.SecurityModel != SecurityModelUSM {
		return nil, fmt.Errorf("%w: %d", ErrUnsupportedSecurityModel, message.GlobalData.SecurityModel)
	}
	if message.GlobalData.MessageID < 0 || int64(message.GlobalData.MessageID) > maxInt32 {
		return nil, wrapParse("msgID", ErrIntegerOutOfRange)
	}
	if message.GlobalData.MaxSize < 484 || int64(message.GlobalData.MaxSize) > maxInt32 {
		return nil, wrapParse("msgMaxSize", ErrIntegerOutOfRange)
	}
	if !message.GlobalData.Flags.Valid() {
		return nil, wrapParse("msgFlags", ErrInvalidValue)
	}

	globalContent := make([]byte, 0, 64)
	globalContent = appendInteger(globalContent, int64(message.GlobalData.MessageID))
	globalContent = appendInteger(globalContent, int64(message.GlobalData.MaxSize))
	globalContent = appendTLV(globalContent, tagOctetString, []byte{byte(message.GlobalData.Flags)})
	globalContent = appendInteger(globalContent, int64(message.GlobalData.SecurityModel))
	globalField := encodeTLV(tagSequence, globalContent)

	usmDER, err := EncodeUSMParameters(message.USM)
	if err != nil {
		return nil, err
	}
	securityField := encodeTLV(tagOctetString, usmDER)

	var dataField []byte
	if message.ScopedPDU != nil {
		dataField, err = EncodeScopedPDU(*message.ScopedPDU)
		if err != nil {
			return nil, err
		}
	} else if message.Encrypted {
		dataField = encodeTLV(tagOctetString, message.EncryptedPDU)
	} else {
		return nil, wrapParse("msgData", ErrInvalidMessage)
	}

	content := make([]byte, 0, len(versionInteger3())+len(globalField)+len(securityField)+len(dataField))
	content = append(content, versionInteger3()...)
	content = append(content, globalField...)
	content = append(content, securityField...)
	content = append(content, dataField...)
	return encodeTLV(tagSequence, content), nil
}

func versionInteger3() []byte { return encodeTLV(tagInteger, []byte{0x03}) }

// MarshalMessage is an alias for EncodeMessage.
func MarshalMessage(message *Message) ([]byte, error) { return EncodeMessage(message) }

// UnmarshalMessage is an alias for DecodeMessage.
func UnmarshalMessage(data []byte) (*Message, error) { return DecodeMessage(data) }

// EncodeUSMParameters encodes the USM SEQUENCE carried by msgSecurityParameters.
func EncodeUSMParameters(parameters USMSecurityParameters) ([]byte, error) {
	if len(parameters.UserName) > 32 {
		return nil, wrapParse("msgUserName", fmtErrorf("%w: length %d exceeds 32", ErrInvalidValue, len(parameters.UserName)))
	}
	if uint64(parameters.EngineBoots) > uint64(maxInt32) || uint64(parameters.EngineTime) > uint64(maxInt32) {
		return nil, wrapParse("USM integer", ErrIntegerOutOfRange)
	}

	content := make([]byte, 0, 128)
	content = appendTLV(content, tagOctetString, parameters.EngineID)
	content = appendInteger(content, int64(parameters.EngineBoots))
	content = appendInteger(content, int64(parameters.EngineTime))
	content = appendTLV(content, tagOctetString, parameters.UserName)
	content = appendTLV(content, tagOctetString, parameters.AuthParameters)
	content = appendTLV(content, tagOctetString, parameters.PrivacyParameters)
	return encodeTLV(tagSequence, content), nil
}

// EncodeScopedPDU encodes a ScopedPDU SEQUENCE.
func EncodeScopedPDU(scoped ScopedPDU) ([]byte, error) {
	pduDER, err := EncodePDU(scoped.PDU)
	if err != nil {
		return nil, err
	}
	content := make([]byte, 0, len(scoped.ContextEngineID)+len(scoped.ContextName)+len(pduDER)+8)
	content = appendTLV(content, tagOctetString, scoped.ContextEngineID)
	content = appendTLV(content, tagOctetString, scoped.ContextName)
	content = append(content, pduDER...)
	return encodeTLV(tagSequence, content), nil
}

// EncodePDU encodes a context-tagged SNMPv2 PDU.
func EncodePDU(pdu PDU) ([]byte, error) {
	if !pdu.Type.known() {
		return nil, wrapParse("PDU", fmt.Errorf("%w: tag %#02x", ErrInvalidPDUType, byte(pdu.Type)))
	}
	if pdu.RequestID < minInt32 || pdu.RequestID > maxInt32 {
		return nil, wrapParse("request-id", ErrIntegerOutOfRange)
	}

	content := make([]byte, 0, 128)
	content = appendInteger(content, pdu.RequestID)

	if pdu.Type == PDUGetBulkRequest {
		if pdu.NonRepeaters < 0 || pdu.NonRepeaters > maxInt32 ||
			pdu.MaxRepetitions < 0 || pdu.MaxRepetitions > maxInt32 {
			return nil, wrapParse("GetBulk integers", ErrIntegerOutOfRange)
		}
		content = appendInteger(content, pdu.NonRepeaters)
		content = appendInteger(content, pdu.MaxRepetitions)
	} else {
		content = appendInteger(content, pdu.ErrorStatus)
		if pdu.ErrorIndex < 0 || pdu.ErrorIndex > maxInt32 {
			return nil, wrapParse("error-index", ErrIntegerOutOfRange)
		}
		content = appendInteger(content, pdu.ErrorIndex)
	}

	bindingsContent := make([]byte, 0, len(pdu.VariableBindings)*32)
	for i := range pdu.VariableBindings {
		bindingDER, err := EncodeVarBind(pdu.VariableBindings[i])
		if err != nil {
			return nil, wrapParse(fmt.Sprintf("variable-bindings[%d]", i), err)
		}
		bindingsContent = append(bindingsContent, bindingDER...)
	}
	content = appendTLV(content, tagSequence, bindingsContent)
	return encodeTLV(byte(pdu.Type), content), nil
}

// EncodeVarBind encodes one VarBind SEQUENCE.
func EncodeVarBind(binding VarBind) ([]byte, error) {
	nameDER, err := encodeOIDTLV(binding.Name)
	if err != nil {
		return nil, wrapParse("VarBind name", err)
	}
	valueDER, err := EncodeValue(binding.Value)
	if err != nil {
		return nil, wrapParse("VarBind value", err)
	}
	content := make([]byte, 0, len(nameDER)+len(valueDER))
	content = append(content, nameDER...)
	content = append(content, valueDER...)
	return encodeTLV(tagSequence, content), nil
}

// MarshalVarBind is an alias for EncodeVarBind.
func MarshalVarBind(binding VarBind) ([]byte, error) { return EncodeVarBind(binding) }

// EncodeValue encodes one SMIv2 value TLV.
func EncodeValue(value Value) ([]byte, error) {
	switch value.Type {
	case ValueInteger:
		return encodeTLV(tagInteger, integerContent(value.Int)), nil

	case ValueOctetString:
		return encodeTLV(tagOctetString, value.Bytes), nil

	case ValueNull:
		if len(value.Bytes) != 0 {
			return nil, wrapParse("NULL", ErrInvalidValue)
		}
		return encodeTLV(tagNull, nil), nil

	case ValueOID:
		return encodeOIDTLV(value.OID)

	case ValueIPAddress:
		if len(value.Bytes) != 4 {
			return nil, wrapParse("IpAddress", fmtErrorf("%w: expected 4 octets, got %d", ErrInvalidValue, len(value.Bytes)))
		}
		return encodeTLV(tagIPAddress, value.Bytes), nil

	case ValueCounter32, ValueGauge32, ValueTimeTicks:
		if value.Uint > mathMaxUint32 {
			return nil, wrapParse("SMIv2 unsigned value", ErrIntegerOverflow)
		}
		return encodeUnsignedApplication(value.Type, value.Uint), nil

	case ValueOpaque:
		return encodeTLV(tagOpaque, value.Bytes), nil

	case ValueCounter64:
		return encodeUnsignedApplication(value.Type, value.Uint), nil

	case ValueNoSuchObject, ValueNoSuchInstance, ValueEndOfMibView:
		if len(value.Bytes) != 0 {
			return nil, wrapParse("SNMP exception value", ErrInvalidValue)
		}
		return encodeTLV(byte(value.Type), nil), nil

	default:
		return nil, wrapParse("SMIv2 value", fmt.Errorf("%w: unsupported tag %#02x", ErrInvalidValue, byte(value.Type)))
	}
}

const mathMaxUint32 = uint64(0xFFFFFFFF)

func encodeUnsignedApplication(tag ValueType, value uint64) []byte {
	var fixed [8]byte
	binary.BigEndian.PutUint64(fixed[:], value)
	start := 0
	for start < 7 && fixed[start] == 0 {
		start++
	}
	content := append([]byte(nil), fixed[start:]...)
	if len(content) > 0 && content[0]&0x80 != 0 {
		padded := make([]byte, len(content)+1)
		copy(padded[1:], content)
		content = padded
	}
	return encodeTLV(byte(tag), content)
}

func appendInteger(dst []byte, value int64) []byte {
	encoded := encodeTLV(tagInteger, integerContent(value))
	return append(dst, encoded...)
}

func appendTLV(dst []byte, tag byte, content []byte) []byte {
	encoded := encodeTLV(tag, content)
	return append(dst, encoded...)
}

func integerContent(value int64) []byte {
	var fixed [8]byte
	binary.BigEndian.PutUint64(fixed[:], uint64(value))

	if value >= 0 {
		start := 0
		for start < 7 && fixed[start] == 0 {
			start++
		}
		content := append([]byte(nil), fixed[start:]...)
		if len(content) > 0 && content[0]&0x80 != 0 {
			padded := make([]byte, len(content)+1)
			copy(padded[1:], content)
			content = padded
		}
		return content
	}

	start := 0
	for start < 7 && fixed[start] == 0xFF && fixed[start+1]&0x80 != 0 {
		start++
	}
	return append([]byte(nil), fixed[start:]...)
}
