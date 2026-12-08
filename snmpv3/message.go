package snmpv3

import (
	"fmt"
)

// DecodeMessage decodes one complete SNMPv3 BER message. The returned byte
// slices alias data; callers that retain the message after reusing data must
// copy the fields they need.
func DecodeMessage(data []byte) (*Message, error) {
	outer, err := readTLV(data, 0)
	if err != nil {
		return nil, wrapParse("SNMPv3 message", err)
	}
	if outer.tag != tagSequence {
		return nil, wrapParse("SNMPv3 message", tagMismatch(tagSequence, outer.tag))
	}
	if outer.next != len(data) {
		return nil, wrapParse("SNMPv3 message", ErrTrailingData)
	}

	layout := &messageLayout{}
	message := &layout.Message
	decodeOID := layout.oidArena.decodeOID
	err = parseMessageContent(outer.content, message, &layout.Scoped, decodeOID)
	if err != nil {
		return nil, err
	}
	return message, nil
}

func parseMessageContent(content []byte, message *Message, scoped *ScopedPDU, decodeOID OIDDecoder) error {
	pos := 0

	versionTLV, err := readExpectedTLV(content, pos, tagInteger)
	if err != nil {
		return wrapParse("msgVersion", err)
	}
	version, err := decodeBoundedInteger(versionTLV.content, 0, maxInt32)
	if err != nil {
		return wrapParse("msgVersion", err)
	}
	if version != 3 {
		return wrapParse("msgVersion", fmt.Errorf("%w: %d", ErrUnsupportedVersion, version))
	}
	message.Version = 3
	pos = versionTLV.next

	globalTLV, err := readExpectedTLV(content, pos, tagSequence)
	if err != nil {
		return wrapParse("msgGlobalData", err)
	}
	globalData, err := parseGlobalData(globalTLV.content)
	if err != nil {
		return err
	}
	message.GlobalData = globalData
	pos = globalTLV.next

	securityTLV, err := readExpectedTLV(content, pos, tagOctetString)
	if err != nil {
		return wrapParse("msgSecurityParameters", err)
	}
	err = decodeUSMParameters(securityTLV.content, &message.USM)
	if err != nil {
		return err
	}
	pos = securityTLV.next
	if message.GlobalData.SecurityModel != SecurityModelUSM {
		return wrapParse("msgSecurityModel", fmt.Errorf("%w: %d", ErrUnsupportedSecurityModel, message.GlobalData.SecurityModel))
	}

	dataTLV, err := readTLV(content, pos)
	if err != nil {
		return wrapParse("msgData", err)
	}
	switch dataTLV.tag {
	case tagSequence:
		err = parseScopedPDUContent(dataTLV.content, scoped, decodeOID)
		if err != nil {
			return err
		}
		message.ScopedPDU = scoped
	case tagOctetString:
		message.Encrypted = true
		message.EncryptedPDU = dataTLV.content
	default:
		return wrapParse("msgData", fmt.Errorf("%w: unexpected choice tag %#02x", ErrInvalidTag, dataTLV.tag))
	}
	pos = dataTLV.next

	if pos != len(content) {
		return wrapParse("msgData", ErrTrailingData)
	}
	return nil
}

func parseGlobalData(content []byte) (GlobalData, error) {
	var global GlobalData
	pos := 0

	messageIDTLV, err := readExpectedTLV(content, pos, tagInteger)
	if err != nil {
		return GlobalData{}, wrapParse("msgID", err)
	}
	messageID, err := decodeBoundedInteger(messageIDTLV.content, 0, maxInt32)
	if err != nil {
		return GlobalData{}, wrapParse("msgID", err)
	}
	global.MessageID = int(messageID)
	pos = messageIDTLV.next

	maxSizeTLV, err := readExpectedTLV(content, pos, tagInteger)
	if err != nil {
		return GlobalData{}, wrapParse("msgMaxSize", err)
	}
	maxSize, err := decodeBoundedInteger(maxSizeTLV.content, 484, maxInt32)
	if err != nil {
		return GlobalData{}, wrapParse("msgMaxSize", err)
	}
	global.MaxSize = int(maxSize)
	pos = maxSizeTLV.next

	flagsTLV, err := readExpectedTLV(content, pos, tagOctetString)
	if err != nil {
		return GlobalData{}, wrapParse("msgFlags", err)
	}
	if len(flagsTLV.content) != 1 {
		return GlobalData{}, wrapParse("msgFlags", fmtErrorf("%w: expected one octet, got %d", ErrInvalidValue, len(flagsTLV.content)))
	}
	global.Flags = MessageFlags(flagsTLV.content[0])
	if !global.Flags.Valid() {
		return GlobalData{}, wrapParse("msgFlags", fmtErrorf("%w: reserved flag bits set in %#02x", ErrInvalidValue, global.Flags))
	}
	pos = flagsTLV.next

	securityModelTLV, err := readExpectedTLV(content, pos, tagInteger)
	if err != nil {
		return GlobalData{}, wrapParse("msgSecurityModel", err)
	}
	securityModel, err := decodeBoundedInteger(securityModelTLV.content, 1, maxInt32)
	if err != nil {
		return GlobalData{}, wrapParse("msgSecurityModel", err)
	}
	global.SecurityModel = int(securityModel)
	pos = securityModelTLV.next

	if pos != len(content) {
		return GlobalData{}, wrapParse("msgGlobalData", ErrTrailingData)
	}
	return global, nil
}

// DecodeUSMParameters decodes the BER SEQUENCE carried inside
// msgSecurityParameters.
func DecodeUSMParameters(data []byte) (*USMSecurityParameters, error) {
	outer, err := readTLV(data, 0)
	if err != nil {
		return nil, wrapParse("USM security parameters", err)
	}
	if outer.tag != tagSequence {
		return nil, wrapParse("USM security parameters", tagMismatch(tagSequence, outer.tag))
	}
	if outer.next != len(data) {
		return nil, wrapParse("USM security parameters", ErrTrailingData)
	}
	parameters := &USMSecurityParameters{}
	if err := parseUSMContent(outer.content, parameters); err != nil {
		return nil, err
	}
	return parameters, nil
}

func decodeUSMParameters(data []byte, parameters *USMSecurityParameters) error {
	outer, err := readTLV(data, 0)
	if err != nil {
		return wrapParse("USM security parameters", err)
	}
	if outer.tag != tagSequence {
		return wrapParse("USM security parameters", tagMismatch(tagSequence, outer.tag))
	}
	if outer.next != len(data) {
		return wrapParse("USM security parameters", ErrTrailingData)
	}
	return parseUSMContent(outer.content, parameters)
}

func parseUSMContent(content []byte, usm *USMSecurityParameters) error {
	pos := 0

	engineIDTLV, err := readExpectedTLV(content, pos, tagOctetString)
	if err != nil {
		return wrapParse("msgAuthoritativeEngineID", err)
	}
	usm.EngineID = engineIDTLV.content
	pos = engineIDTLV.next

	bootsTLV, err := readExpectedTLV(content, pos, tagInteger)
	if err != nil {
		return wrapParse("msgAuthoritativeEngineBoots", err)
	}
	boots, err := decodeBoundedInteger(bootsTLV.content, 0, maxInt32)
	if err != nil {
		return wrapParse("msgAuthoritativeEngineBoots", err)
	}
	usm.EngineBoots = uint32(boots)
	pos = bootsTLV.next

	timeTLV, err := readExpectedTLV(content, pos, tagInteger)
	if err != nil {
		return wrapParse("msgAuthoritativeEngineTime", err)
	}
	engineTime, err := decodeBoundedInteger(timeTLV.content, 0, maxInt32)
	if err != nil {
		return wrapParse("msgAuthoritativeEngineTime", err)
	}
	usm.EngineTime = uint32(engineTime)
	pos = timeTLV.next

	userNameTLV, err := readExpectedTLV(content, pos, tagOctetString)
	if err != nil {
		return wrapParse("msgUserName", err)
	}
	if len(userNameTLV.content) > 32 {
		return wrapParse("msgUserName", fmtErrorf("%w: length %d exceeds 32", ErrInvalidValue, len(userNameTLV.content)))
	}
	usm.UserName = userNameTLV.content
	pos = userNameTLV.next

	authTLV, err := readExpectedTLV(content, pos, tagOctetString)
	if err != nil {
		return wrapParse("msgAuthenticationParameters", err)
	}
	usm.AuthParameters = authTLV.content
	pos = authTLV.next

	privacyTLV, err := readExpectedTLV(content, pos, tagOctetString)
	if err != nil {
		return wrapParse("msgPrivacyParameters", err)
	}
	usm.PrivacyParameters = privacyTLV.content
	pos = privacyTLV.next

	if pos != len(content) {
		return wrapParse("USM security parameters", ErrTrailingData)
	}
	return nil
}

// DecodeScopedPDU decodes a complete ScopedPDU SEQUENCE.
func DecodeScopedPDU(data []byte) (*ScopedPDU, error) {
	outer, err := readTLV(data, 0)
	if err != nil {
		return nil, wrapParse("ScopedPDU", err)
	}
	if outer.tag != tagSequence {
		return nil, wrapParse("ScopedPDU", tagMismatch(tagSequence, outer.tag))
	}
	if outer.next != len(data) {
		return nil, wrapParse("ScopedPDU", ErrTrailingData)
	}
	scoped := &ScopedPDU{}
	if err := parseScopedPDUContent(outer.content, scoped, decodeOID); err != nil {
		return nil, err
	}
	return scoped, nil
}

func parseScopedPDUContent(content []byte, scoped *ScopedPDU, decodeOID OIDDecoder) error {
	pos := 0

	engineTLV, err := readExpectedTLV(content, pos, tagOctetString)
	if err != nil {
		return wrapParse("contextEngineID", err)
	}
	scoped.ContextEngineID = engineTLV.content
	pos = engineTLV.next

	nameTLV, err := readExpectedTLV(content, pos, tagOctetString)
	if err != nil {
		return wrapParse("contextName", err)
	}
	scoped.ContextName = nameTLV.content
	pos = nameTLV.next

	pduTLV, err := readTLV(content, pos)
	if err != nil {
		return wrapParse("PDU", err)
	}
	pdu, err := parsePDU(pduTLV.tag, pduTLV.content, decodeOID)
	if err != nil {
		return err
	}
	scoped.PDU = pdu
	pos = pduTLV.next

	if pos != len(content) {
		return wrapParse("ScopedPDU", ErrTrailingData)
	}
	return nil
}

// DecodePDU decodes one context-tagged SNMPv2 PDU TLV.
func DecodePDU(data []byte) (PDU, error) {
	outer, err := readTLV(data, 0)
	if err != nil {
		return PDU{}, wrapParse("PDU", err)
	}
	if outer.next != len(data) {
		return PDU{}, wrapParse("PDU", ErrTrailingData)
	}
	return parsePDU(outer.tag, outer.content, decodeOID)
}

func parsePDU(tag byte, content []byte, decodeOID OIDDecoder) (PDU, error) {
	pdu := PDU{Type: PDUType(tag)}
	if !pdu.Type.known() {
		return PDU{}, wrapParse("PDU", fmt.Errorf("%w: tag %#02x", ErrInvalidPDUType, tag))
	}
	if tag&0x20 == 0 {
		return PDU{}, wrapParse("PDU", fmt.Errorf("%w: tag %#02x is not constructed", ErrInvalidPDUType, tag))
	}

	pos := 0
	requestTLV, err := readExpectedTLV(content, pos, tagInteger)
	if err != nil {
		return PDU{}, wrapParse("request-id", err)
	}
	requestID, err := decodeBoundedInteger(requestTLV.content, minInt32, maxInt32)
	if err != nil {
		return PDU{}, wrapParse("request-id", err)
	}
	pdu.RequestID = requestID
	pos = requestTLV.next

	secondTLV, err := readExpectedTLV(content, pos, tagInteger)
	if err != nil {
		return PDU{}, wrapParse("PDU second integer", err)
	}
	pos = secondTLV.next

	thirdTLV, err := readExpectedTLV(content, pos, tagInteger)
	if err != nil {
		return PDU{}, wrapParse("PDU third integer", err)
	}
	pos = thirdTLV.next

	bindingsTLV, err := readExpectedTLV(content, pos, tagSequence)
	if err != nil {
		return PDU{}, wrapParse("variable-bindings", err)
	}
	if bindingsTLV.next != len(content) {
		return PDU{}, wrapParse("PDU", ErrTrailingData)
	}

	if pdu.Type == PDUGetBulkRequest {
		nonRepeaters, err := decodeBoundedInteger(secondTLV.content, 0, maxInt32)
		if err != nil {
			return PDU{}, wrapParse("non-repeaters", err)
		}
		maxRepetitions, err := decodeBoundedInteger(thirdTLV.content, 0, maxInt32)
		if err != nil {
			return PDU{}, wrapParse("max-repetitions", err)
		}
		pdu.NonRepeaters = nonRepeaters
		pdu.MaxRepetitions = maxRepetitions
	} else {
		errorStatus, err := decodeCanonicalInteger(secondTLV.content)
		if err != nil {
			return PDU{}, wrapParse("error-status", err)
		}
		errorIndex, err := decodeBoundedInteger(thirdTLV.content, 0, maxInt32)
		if err != nil {
			return PDU{}, wrapParse("error-index", err)
		}
		pdu.ErrorStatus = errorStatus
		pdu.ErrorIndex = errorIndex
	}

	bindings, err := parseVarBindList(bindingsTLV.content, decodeOID)
	if err != nil {
		return PDU{}, err
	}
	pdu.VariableBindings = bindings
	return pdu, nil
}

func parseVarBindList(content []byte, decodeOID OIDDecoder) ([]VarBind, error) {
	count, err := countTLVItems(content)
	if err != nil {
		return nil, wrapParse("variable-bindings", err)
	}
	bindings := make([]VarBind, count)
	pos := 0
	index := 0
	for pos < len(content) {
		item, err := readTLV(content, pos)
		if err != nil {
			return nil, wrapParse("variable-bindings", err)
		}
		if item.tag != tagSequence {
			return nil, wrapParse("VarBind", tagMismatch(tagSequence, item.tag))
		}
		binding, err := parseVarBindContent(item.content, decodeOID)
		if err != nil {
			return nil, err
		}
		bindings[index] = binding
		index++
		pos = item.next
	}
	return bindings, nil
}

func countTLVItems(content []byte) (int, error) {
	count := 0
	pos := 0
	for pos < len(content) {
		item, err := readTLV(content, pos)
		if err != nil {
			return 0, err
		}
		count++
		pos = item.next
	}
	return count, nil
}

// DecodeVarBind decodes one complete VarBind SEQUENCE.
func DecodeVarBind(data []byte) (VarBind, error) {
	outer, err := readTLV(data, 0)
	if err != nil {
		return VarBind{}, wrapParse("VarBind", err)
	}
	if outer.tag != tagSequence {
		return VarBind{}, wrapParse("VarBind", tagMismatch(tagSequence, outer.tag))
	}
	if outer.next != len(data) {
		return VarBind{}, wrapParse("VarBind", ErrTrailingData)
	}
	return parseVarBindContent(outer.content, decodeOID)
}

func parseVarBindContent(content []byte, decodeOID OIDDecoder) (VarBind, error) {
	var binding VarBind
	pos := 0

	nameTLV, err := readExpectedTLV(content, pos, tagOID)
	if err != nil {
		return VarBind{}, wrapParse("VarBind name", err)
	}
	name, err := decodeOID(nameTLV.content)
	if err != nil {
		return VarBind{}, wrapParse("VarBind name", err)
	}
	binding.Name = name
	pos = nameTLV.next

	valueTLV, err := readTLV(content, pos)
	if err != nil {
		return VarBind{}, wrapParse("VarBind value", err)
	}
	value, err := decodeValueWithOID(valueTLV.tag, valueTLV.content, decodeOID)
	if err != nil {
		return VarBind{}, err
	}
	binding.Value = value
	pos = valueTLV.next

	if pos != len(content) {
		return VarBind{}, wrapParse("VarBind", ErrTrailingData)
	}
	return binding, nil
}

// DecodeValue decodes one complete SMIv2 value TLV.
func DecodeValue(data []byte) (Value, error) {
	item, err := readTLV(data, 0)
	if err != nil {
		return Value{}, wrapParse("SMIv2 value", err)
	}
	if item.next != len(data) {
		return Value{}, wrapParse("SMIv2 value", ErrTrailingData)
	}
	return decodeValue(item.tag, item.content)
}

// DecodeOID decodes one complete OBJECT IDENTIFIER TLV.
func DecodeOID(data []byte) (OID, error) {
	item, err := readExpectedTLV(data, 0, tagOID)
	if err != nil {
		return nil, wrapParse("OID", err)
	}
	if item.next != len(data) {
		return nil, wrapParse("OID", ErrTrailingData)
	}
	return decodeOID(item.content)
}

// DecodeMessageBytes is a convenience alias for DecodeMessage.
func DecodeMessageBytes(data []byte) (*Message, error) { return DecodeMessage(data) }
