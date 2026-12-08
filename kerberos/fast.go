package kerberos

import (
	"fmt"
	"math"
	"strconv"
	"time"
)

type fastCursor struct {
	b   []byte
	pos int
}

func readFastLength(data []byte, offset int) (int, int, error) {
	if offset >= len(data) {
		return 0, offset, decodeError(offset, "", ErrTruncated)
	}
	first := data[offset]
	offset++
	if first&0x80 == 0 {
		return int(first), offset, nil
	}

	count := int(first & 0x7f)
	if count == 0 {
		return 0, offset, decodeError(offset, "", ErrIndefiniteLength)
	}
	if count > strconv.IntSize/8 {
		return 0, offset, decodeError(offset, "", ErrLengthTooLarge)
	}

	var value uint64
	for i := 0; i < count; i++ {
		if offset >= len(data) {
			return 0, offset, decodeError(offset, "", ErrTruncated)
		}
		b := data[offset]
		offset++
		value = (value << 8) | uint64(b)
		if value == 0 {
			return 0, offset, decodeError(offset, "", ErrNonMinimalLength)
		}
	}
	if value < 0x80 {
		return 0, offset, decodeError(offset, "", ErrNonMinimalLength)
	}
	if value > uint64(math.MaxInt) {
		return 0, offset, decodeError(offset, "", ErrLengthTooLarge)
	}
	return int(value), offset, nil
}

func readFastTLV(data []byte, offset int, wantTag byte) ([]byte, int, error) {
	if offset >= len(data) {
		return nil, offset, decodeError(offset, "", ErrTruncated)
	}
	if data[offset] != wantTag {
		err := fmt.Errorf("%w: expected tag 0x%02x, got 0x%02x", ErrUnexpectedTag, wantTag, data[offset])
		return nil, offset, decodeError(offset, "", err)
	}
	length, contentStart, err := readFastLength(data, offset+1)
	if err != nil {
		return nil, offset, err
	}
	if length > len(data)-contentStart {
		return nil, contentStart, decodeError(contentStart, "", ErrTruncated)
	}
	return data[contentStart : contentStart+length], contentStart + length, nil
}

func readFastSequence(data []byte) ([]byte, error) {
	content, end, err := readFastTLV(data, 0, 0x30)
	if err != nil {
		return nil, err
	}
	if end != len(data) {
		return nil, decodeError(end, "", fmt.Errorf("%w: %d unexpected byte(s)", ErrTrailingBytes, len(data)-end))
	}
	return content, nil
}

func readFastApplication(data []byte, applicationTag byte) ([]byte, error) {
	applicationContent, end, err := readFastTLV(data, 0, applicationTag)
	if err != nil {
		return nil, err
	}
	if end != len(data) {
		return nil, decodeError(end, "", fmt.Errorf("%w: %d unexpected byte(s)", ErrTrailingBytes, len(data)-end))
	}
	return readFastSequence(applicationContent)
}

func (c *fastCursor) take(wantTag byte) ([]byte, error) {
	content, end, err := readFastTLV(c.b, c.pos, wantTag)
	if err != nil {
		return nil, err
	}
	c.pos = end
	return content, nil
}

func (c *fastCursor) requireEnd(field string) error {
	if c.pos == len(c.b) {
		return nil
	}
	return decodeError(c.pos, field, fmt.Errorf("%w: unexpected tag 0x%02x", ErrUnexpectedTag, c.b[c.pos]))
}

func (c *fastCursor) contextPrimitive(number uint64, innerTag byte, required bool, field string) ([]byte, bool, error) {
	if number >= 0x1f {
		return nil, false, decodeError(c.pos, field, fmt.Errorf("%w: unsupported context tag %d", ErrUnexpectedTag, number))
	}
	wantOuter := byte(ClassContextSpecific<<6 | 0x20 | number)
	if c.pos >= len(c.b) {
		if required {
			return nil, false, decodeError(c.pos, field, fmt.Errorf("%w: missing context [%d]", ErrUnexpectedTag, number))
		}
		return nil, false, nil
	}
	if c.b[c.pos] != wantOuter {
		if required {
			if _, err := c.take(wantOuter); err != nil {
				return nil, false, err
			}
		}
		return nil, false, nil
	}
	outer, err := c.take(wantOuter)
	if err != nil {
		return nil, false, err
	}
	inner, end, err := readFastTLV(outer, 0, innerTag)
	if err != nil {
		return nil, true, decodeError(c.pos, field, err)
	}
	if end != len(outer) {
		return nil, true, decodeError(end, field, fmt.Errorf("%w: context [%d] contains multiple TLVs", ErrTrailingBytes, number))
	}
	return inner, true, nil
}

func fastContextInt(c *fastCursor, number uint64, required bool, field string) (int64, bool, error) {
	content, present, err := c.contextPrimitive(number, byte(TagInteger), required, field)
	if err != nil || !present {
		return 0, present, err
	}
	value, err := DecodeInteger(content)
	if err != nil {
		return 0, true, decodeError(0, field, err)
	}
	return value, true, nil
}

func fastContextString(c *fastCursor, number uint64, required bool, field string) (string, bool, error) {
	content, present, err := c.contextPrimitive(number, byte(TagGeneralString), required, field)
	if err != nil || !present {
		return "", false, err
	}
	value, err := DecodeKerberosString(content)
	if err != nil {
		return "", true, decodeError(0, field, err)
	}
	return value, true, nil
}

func fastContextTime(c *fastCursor, number uint64, required bool, field string) (time.Time, bool, error) {
	content, present, err := c.contextPrimitive(number, byte(TagGeneralizedTime), required, field)
	if err != nil || !present {
		return time.Time{}, false, err
	}
	value, err := DecodeGeneralizedTime(content)
	if err != nil {
		return time.Time{}, true, decodeError(0, field, err)
	}
	return value, true, nil
}

func fastContextOctet(c *fastCursor, number uint64, required bool, field string) ([]byte, bool, error) {
	return c.contextPrimitive(number, byte(TagOctetString), required, field)
}

func parsePrincipalNameFast(data []byte) (PrincipalName, error) {
	sequenceContent, err := readFastSequence(data)
	if err != nil {
		return PrincipalName{}, err
	}
	return parsePrincipalContentFast(sequenceContent)
}

func parsePrincipalContentFast(content []byte) (PrincipalName, error) {
	cursor := &fastCursor{b: content}
	nameTypeContent, _, err := cursor.contextPrimitive(0, byte(TagInteger), true, "PrincipalName.name-type")
	if err != nil {
		return PrincipalName{}, err
	}
	nameType, err := DecodeInt32(nameTypeContent)
	if err != nil {
		return PrincipalName{}, err
	}
	nameField, err := cursor.take(0xa1)
	if err != nil {
		return PrincipalName{}, err
	}
	nameSequenceContent, err := readFastSequence(nameField)
	if err != nil {
		return PrincipalName{}, decodeError(cursor.pos, "PrincipalName.name-string", err)
	}

	components := make([]string, 0, 4)
	componentCursor := &fastCursor{b: nameSequenceContent}
	for componentCursor.pos < len(componentCursor.b) {
		componentContent, end, err := readFastTLV(componentCursor.b, componentCursor.pos, byte(TagGeneralString))
		if err != nil {
			return PrincipalName{}, err
		}
		component, err := DecodeKerberosString(componentContent)
		if err != nil {
			return PrincipalName{}, decodeError(componentCursor.pos, "PrincipalName.name-string", err)
		}
		if err := ValidateKerberosText(component); err != nil {
			return PrincipalName{}, fmt.Errorf("kerberos: PrincipalName component: %w", err)
		}
		components = append(components, component)
		componentCursor.pos = end
	}
	if len(components) == 0 {
		return PrincipalName{}, fmt.Errorf("kerberos: PrincipalName: %w: empty name-string sequence", ErrInvalidPrincipal)
	}
	if err := cursor.requireEnd("PrincipalName"); err != nil {
		return PrincipalName{}, err
	}
	return PrincipalName{NameType: int64(nameType), Components: components}, nil
}

func parseEncryptedDataFast(data []byte) (EncryptedData, error) {
	sequenceContent, err := readFastSequence(data)
	if err != nil {
		return EncryptedData{}, err
	}
	cursor := &fastCursor{b: sequenceContent}
	etype, _, err := fastContextInt(cursor, 0, true, "EncryptedData.etype")
	if err != nil {
		return EncryptedData{}, err
	}
	kvno, hasKVNO, err := fastContextInt(cursor, 1, false, "EncryptedData.kvno")
	if err != nil {
		return EncryptedData{}, err
	}
	cipher, _, err := fastContextOctet(cursor, 2, true, "EncryptedData.cipher")
	if err != nil {
		return EncryptedData{}, err
	}
	if err := cursor.requireEnd("EncryptedData"); err != nil {
		return EncryptedData{}, err
	}
	result := EncryptedData{EType: etype, KVNO: kvno, HasKVNO: hasKVNO, Cipher: cipher}
	if err := result.Validate(); err != nil {
		return EncryptedData{}, err
	}
	return result, nil
}

func parseAuthorizationEntryContentFast(content []byte) (AuthorizationEntry, error) {
	cursor := &fastCursor{b: content}
	adType, _, err := fastContextInt(cursor, 0, true, "AuthorizationData.ad-type")
	if err != nil {
		return AuthorizationEntry{}, err
	}
	adData, _, err := fastContextOctet(cursor, 1, true, "AuthorizationData.ad-data")
	if err != nil {
		return AuthorizationEntry{}, err
	}
	if err := cursor.requireEnd("AuthorizationData element"); err != nil {
		return AuthorizationEntry{}, err
	}
	entry := AuthorizationEntry{ADType: adType, ADData: adData}
	if err := entry.Validate(); err != nil {
		return AuthorizationEntry{}, err
	}
	return entry, nil
}

func parseAuthorizationDataFast(data []byte) (AuthorizationData, error) {
	sequenceContent, err := readFastSequence(data)
	if err != nil {
		return nil, err
	}
	entries := make(AuthorizationData, 0, 4)
	cursor := &fastCursor{b: sequenceContent}
	for cursor.pos < len(cursor.b) {
		entryContent, end, err := readFastTLV(cursor.b, cursor.pos, 0x30)
		if err != nil {
			return nil, err
		}
		entry, err := parseAuthorizationEntryContentFast(entryContent)
		if err != nil {
			return nil, err
		}
		entries = append(entries, entry)
		cursor.pos = end
	}
	return entries, nil
}

func parseChecksumFast(data []byte) (Checksum, error) {
	content, err := readFastSequence(data)
	if err != nil {
		return Checksum{}, err
	}
	cursor := &fastCursor{b: content}
	checksumType, _, err := fastContextInt(cursor, 0, true, "Checksum.cksumtype")
	if err != nil {
		return Checksum{}, err
	}
	value, _, err := fastContextOctet(cursor, 1, true, "Checksum.checksum")
	if err != nil {
		return Checksum{}, err
	}
	if err := cursor.requireEnd("Checksum"); err != nil {
		return Checksum{}, err
	}
	result := Checksum{Type: checksumType, Value: value}
	return result, result.Validate()
}

func parseEncryptionKeyFast(data []byte) (EncryptionKey, error) {
	content, err := readFastSequence(data)
	if err != nil {
		return EncryptionKey{}, err
	}
	cursor := &fastCursor{b: content}
	keyType, _, err := fastContextInt(cursor, 0, true, "EncryptionKey.keytype")
	if err != nil {
		return EncryptionKey{}, err
	}
	keyValue, _, err := fastContextOctet(cursor, 1, true, "EncryptionKey.keyvalue")
	if err != nil {
		return EncryptionKey{}, err
	}
	if err := cursor.requireEnd("EncryptionKey"); err != nil {
		return EncryptionKey{}, err
	}
	result := EncryptionKey{KeyType: keyType, KeyValue: keyValue}
	return result, result.Validate()
}

func parseTicketContentFast(content []byte) (Ticket, error) {
	cursor := &fastCursor{b: content}
	tktVNO, _, err := fastContextInt(cursor, 0, true, "Ticket.tkt-vno")
	if err != nil {
		return Ticket{}, err
	}
	if tktVNO != 5 {
		return Ticket{}, decodeError(0, "Ticket.tkt-vno", fmt.Errorf("%w: %d", ErrUnsupportedVersion, tktVNO))
	}
	realm, _, err := fastContextString(cursor, 1, true, "Ticket.realm")
	if err != nil {
		return Ticket{}, err
	}
	if err := ValidateKerberosText(realm); err != nil {
		return Ticket{}, fmt.Errorf("kerberos: Ticket.realm: %w", err)
	}
	snameField, err := cursor.take(0xa2)
	if err != nil {
		return Ticket{}, err
	}
	sname, err := parsePrincipalNameFast(snameField)
	if err != nil {
		return Ticket{}, fmt.Errorf("kerberos: Ticket.sname: %w", err)
	}
	encPartField, err := cursor.take(0xa3)
	if err != nil {
		return Ticket{}, err
	}
	encPart, err := parseEncryptedDataFast(encPartField)
	if err != nil {
		return Ticket{}, fmt.Errorf("kerberos: Ticket.enc-part: %w", err)
	}
	if err := cursor.requireEnd("Ticket"); err != nil {
		return Ticket{}, err
	}
	return Ticket{TktVNO: tktVNO, Realm: realm, SName: sname, EncPart: encPart}, nil
}

func ParseTicket(data []byte) (Ticket, error) {
	sequenceContent, err := readFastApplication(data, 0x61)
	if err != nil {
		return Ticket{}, err
	}
	return parseTicketContentFast(sequenceContent)
}

func parseAuthenticatorContentFast(content []byte) (Authenticator, error) {
	cursor := &fastCursor{b: content}
	vno, _, err := fastContextInt(cursor, 0, true, "Authenticator.authenticator-vno")
	if err != nil {
		return Authenticator{}, err
	}
	if vno != 5 {
		return Authenticator{}, decodeError(0, "Authenticator.authenticator-vno", fmt.Errorf("%w: %d", ErrUnsupportedVersion, vno))
	}
	realm, _, err := fastContextString(cursor, 1, true, "Authenticator.crealm")
	if err != nil {
		return Authenticator{}, err
	}
	if err := ValidateKerberosText(realm); err != nil {
		return Authenticator{}, fmt.Errorf("kerberos: Authenticator.crealm: %w", err)
	}
	cnameField, err := cursor.take(0xa2)
	if err != nil {
		return Authenticator{}, err
	}
	cname, err := parsePrincipalNameFast(cnameField)
	if err != nil {
		return Authenticator{}, fmt.Errorf("kerberos: Authenticator.cname: %w", err)
	}

	result := Authenticator{AuthenticatorVNO: vno, Realm: realm, CName: cname}

	if cursor.pos < len(cursor.b) && cursor.b[cursor.pos] == 0xa3 {
		checksumField, err := cursor.take(0xa3)
		if err != nil {
			return Authenticator{}, err
		}
		checksum, err := parseChecksumFast(checksumField)
		if err != nil {
			return Authenticator{}, fmt.Errorf("kerberos: Authenticator.cksum: %w", err)
		}
		result.Checksum = checksum
		result.HasChecksum = true
	}

	cusec, _, err := fastContextInt(cursor, 4, true, "Authenticator.cusec")
	if err != nil {
		return Authenticator{}, err
	}
	if cusec < 0 || cusec > 999999 {
		return Authenticator{}, decodeError(0, "Authenticator.cusec", fmt.Errorf("%w: %d", ErrInvalidTime, cusec))
	}
	result.CUSec = cusec

	ctime, _, err := fastContextTime(cursor, 5, true, "Authenticator.ctime")
	if err != nil {
		return Authenticator{}, err
	}
	result.CTime = ctime

	if cursor.pos < len(cursor.b) && cursor.b[cursor.pos] == 0xa6 {
		subKeyField, err := cursor.take(0xa6)
		if err != nil {
			return Authenticator{}, err
		}
		subKey, err := parseEncryptionKeyFast(subKeyField)
		if err != nil {
			return Authenticator{}, fmt.Errorf("kerberos: Authenticator.subkey: %w", err)
		}
		result.SubKey = subKey
		result.HasSubKey = true
	}

	sequenceNumber, hasSequenceNumber, err := fastContextInt(cursor, 7, false, "Authenticator.seq-number")
	if err != nil {
		return Authenticator{}, err
	}
	result.SequenceNumber = sequenceNumber
	result.HasSequenceNumber = hasSequenceNumber
	if hasSequenceNumber && (sequenceNumber < 0 || sequenceNumber > math.MaxUint32) {
		return Authenticator{}, decodeError(0, "Authenticator.seq-number", fmt.Errorf("%w: %d", ErrIntegerOutOfRange, sequenceNumber))
	}

	if cursor.pos < len(cursor.b) && cursor.b[cursor.pos] == 0xa8 {
		authorizationField, err := cursor.take(0xa8)
		if err != nil {
			return Authenticator{}, err
		}
		authorizationData, err := parseAuthorizationDataFast(authorizationField)
		if err != nil {
			return Authenticator{}, fmt.Errorf("kerberos: Authenticator.authorization-data: %w", err)
		}
		result.AuthorizationData = authorizationData
		result.HasAuthorizationData = true
	}

	if err := cursor.requireEnd("Authenticator"); err != nil {
		return Authenticator{}, err
	}
	return result, nil
}

func ParseAuthenticator(data []byte) (Authenticator, error) {
	sequenceContent, err := readFastApplication(data, 0x62)
	if err != nil {
		return Authenticator{}, err
	}
	return parseAuthenticatorContentFast(sequenceContent)
}

func parseAPReqContentFast(content []byte) (APReq, error) {
	cursor := &fastCursor{b: content}
	pvno, _, err := fastContextInt(cursor, 0, true, "AP-REQ.pvno")
	if err != nil {
		return APReq{}, err
	}
	if pvno != 5 {
		return APReq{}, decodeError(0, "AP-REQ.pvno", fmt.Errorf("%w: %d", ErrUnsupportedVersion, pvno))
	}
	msgType, _, err := fastContextInt(cursor, 1, true, "AP-REQ.msg-type")
	if err != nil {
		return APReq{}, err
	}
	if msgType != 14 {
		return APReq{}, decodeError(0, "AP-REQ.msg-type", fmt.Errorf("%w: %d", ErrUnexpectedMessageType, msgType))
	}
	optionsField, err := cursor.take(0xa2)
	if err != nil {
		return APReq{}, err
	}
	optionsContent, end, err := readFastTLV(optionsField, 0, byte(TagBitString))
	if err != nil {
		return APReq{}, err
	}
	if end != len(optionsField) {
		return APReq{}, decodeError(end, "AP-REQ.ap-options", ErrTrailingBytes)
	}
	options, err := DecodeBitString(optionsContent)
	if err != nil {
		return APReq{}, decodeError(0, "AP-REQ.ap-options", err)
	}
	ticketField, err := cursor.take(0xa3)
	if err != nil {
		return APReq{}, err
	}
	ticket, err := ParseTicket(ticketField)
	if err != nil {
		return APReq{}, fmt.Errorf("kerberos: AP-REQ.ticket: %w", err)
	}
	authenticatorField, err := cursor.take(0xa4)
	if err != nil {
		return APReq{}, err
	}
	authenticator, err := ParseAuthenticator(authenticatorField)
	if err != nil {
		return APReq{}, fmt.Errorf("kerberos: AP-REQ.authenticator: %w", err)
	}
	if err := cursor.requireEnd("AP-REQ"); err != nil {
		return APReq{}, err
	}
	return APReq{
		PVNO:          pvno,
		MsgType:       msgType,
		Options:       options,
		Ticket:        ticket,
		Authenticator: authenticator,
	}, nil
}

func ParseAPReq(data []byte) (APReq, error) {
	sequenceContent, err := readFastApplication(data, 0x6e)
	if err != nil {
		return APReq{}, err
	}
	return parseAPReqContentFast(sequenceContent)
}
