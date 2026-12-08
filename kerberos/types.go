package kerberos

import (
	"fmt"
	"math"
)

type BitString struct {
	UnusedBits int
	Data       []byte
}

type APOptions = BitString

func (b BitString) Bit(index int) bool {
	if index < 0 {
		return false
	}
	byteIndex := index / 8
	if byteIndex >= len(b.Data) {
		return false
	}
	bitIndex := uint(index % 8)
	if byteIndex == len(b.Data)-1 && b.UnusedBits > 0 && int(bitIndex) >= 8-b.UnusedBits {
		return false
	}
	return b.Data[byteIndex]&(0x80>>bitIndex) != 0
}

func NewAPOptions(reserved, useSessionKey, mutualRequired bool) APOptions {
	data := make([]byte, 4)
	setBit := func(index int) {
		data[index/8] |= 0x80 >> uint(index%8)
	}
	if reserved {
		setBit(0)
	}
	if useSessionKey {
		setBit(1)
	}
	if mutualRequired {
		setBit(2)
	}
	return APOptions{UnusedBits: 0, Data: data}
}

type PrincipalName struct {
	NameType   int64
	Components []string
}

func (p PrincipalName) Validate() error {
	if p.NameType < math.MinInt32 || p.NameType > math.MaxInt32 {
		return fmt.Errorf("kerberos: PrincipalName: %w: name-type %d", ErrIntegerOutOfRange, p.NameType)
	}
	if len(p.Components) == 0 {
		return fmt.Errorf("kerberos: PrincipalName: %w: name-string has no components", ErrInvalidPrincipal)
	}
	for i, component := range p.Components {
		if err := ValidateKerberosText(component); err != nil {
			return fmt.Errorf("kerberos: PrincipalName component %d: %w", i, err)
		}
	}
	return nil
}

func (p PrincipalName) Encode() ([]byte, error) {
	if err := p.Validate(); err != nil {
		return nil, err
	}
	var nameSequence []byte
	for _, component := range p.Components {
		nameSequence = AppendGeneralString(nameSequence, component)
	}
	nameSequenceTLV := AppendSequence(nil, nameSequence)
	sequenceContent := AppendContext(nil, 0, AppendInteger(nil, p.NameType))
	sequenceContent = AppendContext(sequenceContent, 1, nameSequenceTLV)
	return AppendSequence(nil, sequenceContent), nil
}

func ParsePrincipalName(data []byte) (PrincipalName, error) {
	sequence, err := ReadOneTLV(data)
	if err != nil {
		return PrincipalName{}, err
	}
	if err := expectUniversal(sequence, TagSequence, true, "PrincipalName"); err != nil {
		return PrincipalName{}, err
	}

	cursor := &sequenceCursor{data: sequence.Content}
	nameType, _, err := readContextInt(cursor, 0, true, "PrincipalName")
	if err != nil {
		return PrincipalName{}, err
	}

	nameField, _, err := cursor.takeContext(1, true, "PrincipalName")
	if err != nil {
		return PrincipalName{}, err
	}
	nameSequence, err := ReadOneTLV(nameField.Content)
	if err != nil {
		return PrincipalName{}, decodeError(nameField.Offset, "PrincipalName.name-string", err)
	}
	if err := expectUniversal(nameSequence, TagSequence, true, "PrincipalName.name-string"); err != nil {
		return PrincipalName{}, err
	}

	components := make([]string, 0, 4)
	componentCursor := &sequenceCursor{data: nameSequence.Content}
	for componentCursor.off < len(componentCursor.data) {
		item, _, err := ReadTLV(componentCursor.data, componentCursor.off)
		if err != nil {
			return PrincipalName{}, err
		}
		if err := expectUniversal(item, TagGeneralString, false, "PrincipalName.name-string"); err != nil {
			return PrincipalName{}, err
		}
		component, err := DecodeKerberosString(item.Content)
		if err != nil {
			return PrincipalName{}, decodeError(item.Offset, "PrincipalName.name-string", err)
		}
		if err := ValidateKerberosText(component); err != nil {
			return PrincipalName{}, fmt.Errorf("kerberos: PrincipalName component: %w", err)
		}
		components = append(components, component)
		componentCursor.off = item.End
	}
	if len(components) == 0 {
		return PrincipalName{}, fmt.Errorf("kerberos: PrincipalName: %w: empty name-string sequence", ErrInvalidPrincipal)
	}
	if err := cursor.requireEnd("PrincipalName"); err != nil {
		return PrincipalName{}, err
	}

	name := PrincipalName{NameType: nameType, Components: components}
	if err := name.Validate(); err != nil {
		return PrincipalName{}, err
	}
	return name, nil
}

func ParseRealm(data []byte) (string, error) {
	value, err := ReadOneTLV(data)
	if err != nil {
		return "", err
	}
	if err := expectUniversal(value, TagGeneralString, false, "Realm"); err != nil {
		return "", err
	}
	realm, err := DecodeKerberosString(value.Content)
	if err != nil {
		return "", decodeError(value.Offset, "Realm", err)
	}
	if err := ValidateKerberosText(realm); err != nil {
		return "", fmt.Errorf("kerberos: Realm: %w", err)
	}
	return realm, nil
}

type EncryptedData struct {
	EType   int64
	KVNO    int64
	HasKVNO bool
	Cipher  []byte
}

func (e EncryptedData) Validate() error {
	if e.EType < math.MinInt32 || e.EType > math.MaxInt32 {
		return fmt.Errorf("kerberos: EncryptedData: %w: etype %d", ErrIntegerOutOfRange, e.EType)
	}
	if e.HasKVNO && (e.KVNO < 0 || e.KVNO > math.MaxUint32) {
		return fmt.Errorf("kerberos: EncryptedData: %w: kvno %d", ErrIntegerOutOfRange, e.KVNO)
	}
	return nil
}

func (e EncryptedData) Encode() ([]byte, error) {
	if err := e.Validate(); err != nil {
		return nil, err
	}
	content := AppendContext(nil, 0, AppendInteger(nil, e.EType))
	if e.HasKVNO {
		content = AppendContext(content, 1, AppendInteger(nil, e.KVNO))
	}
	content = AppendContext(content, 2, AppendOctetString(nil, e.Cipher))
	return AppendSequence(nil, content), nil
}

func ParseEncryptedData(data []byte) (EncryptedData, error) {
	sequence, err := ReadOneTLV(data)
	if err != nil {
		return EncryptedData{}, err
	}
	if err := expectUniversal(sequence, TagSequence, true, "EncryptedData"); err != nil {
		return EncryptedData{}, err
	}

	cursor := &sequenceCursor{data: sequence.Content}
	etype, _, err := readContextInt(cursor, 0, true, "EncryptedData.etype")
	if err != nil {
		return EncryptedData{}, err
	}
	kvno, hasKVNO, err := readContextInt(cursor, 1, false, "EncryptedData.kvno")
	if err != nil {
		return EncryptedData{}, err
	}
	cipher, _, err := readContextOctet(cursor, 2, true, "EncryptedData.cipher")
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

type AuthorizationEntry struct {
	ADType int64
	ADData []byte
}

func (a AuthorizationEntry) Validate() error {
	if a.ADType < math.MinInt32 || a.ADType > math.MaxInt32 {
		return fmt.Errorf("kerberos: AuthorizationEntry: %w: ad-type %d", ErrIntegerOutOfRange, a.ADType)
	}
	return nil
}

func (a AuthorizationEntry) Encode() ([]byte, error) {
	if err := a.Validate(); err != nil {
		return nil, err
	}
	content := AppendContext(nil, 0, AppendInteger(nil, a.ADType))
	content = AppendContext(content, 1, AppendOctetString(nil, a.ADData))
	return AppendSequence(nil, content), nil
}

func ParseAuthorizationEntry(data []byte) (AuthorizationEntry, error) {
	sequence, err := ReadOneTLV(data)
	if err != nil {
		return AuthorizationEntry{}, err
	}
	if err := expectUniversal(sequence, TagSequence, true, "AuthorizationData element"); err != nil {
		return AuthorizationEntry{}, err
	}
	return parseAuthorizationEntryContent(sequence.Content)
}

func parseAuthorizationEntryContent(content []byte) (AuthorizationEntry, error) {
	cursor := &sequenceCursor{data: content}
	adType, _, err := readContextInt(cursor, 0, true, "AuthorizationData.ad-type")
	if err != nil {
		return AuthorizationEntry{}, err
	}
	adData, _, err := readContextOctet(cursor, 1, true, "AuthorizationData.ad-data")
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

type AuthorizationData []AuthorizationEntry

func (data AuthorizationData) Encode() ([]byte, error) {
	content := make([]byte, 0)
	for _, entry := range data {
		encoded, err := entry.Encode()
		if err != nil {
			return nil, err
		}
		content = append(content, encoded...)
	}
	return AppendSequence(nil, content), nil
}

func ParseAuthorizationData(data []byte) (AuthorizationData, error) {
	sequence, err := ReadOneTLV(data)
	if err != nil {
		return nil, err
	}
	if err := expectUniversal(sequence, TagSequence, true, "AuthorizationData"); err != nil {
		return nil, err
	}

	entries := make(AuthorizationData, 0, 4)
	cursor := &sequenceCursor{data: sequence.Content}
	for cursor.off < len(cursor.data) {
		item, _, err := ReadTLV(cursor.data, cursor.off)
		if err != nil {
			return nil, err
		}
		if err := expectUniversal(item, TagSequence, true, "AuthorizationData"); err != nil {
			return nil, err
		}
		entry, err := parseAuthorizationEntryContent(item.Content)
		if err != nil {
			return nil, err
		}
		entries = append(entries, entry)
		cursor.off = item.End
	}
	return entries, nil
}

type Checksum struct {
	Type  int64
	Value []byte
}

func (c Checksum) Validate() error {
	if c.Type < math.MinInt32 || c.Type > math.MaxInt32 {
		return fmt.Errorf("kerberos: Checksum: %w: type %d", ErrIntegerOutOfRange, c.Type)
	}
	return nil
}

func (c Checksum) Encode() ([]byte, error) {
	if err := c.Validate(); err != nil {
		return nil, err
	}
	content := AppendContext(nil, 0, AppendInteger(nil, c.Type))
	content = AppendContext(content, 1, AppendOctetString(nil, c.Value))
	return AppendSequence(nil, content), nil
}

func ParseChecksum(data []byte) (Checksum, error) {
	sequence, err := ReadOneTLV(data)
	if err != nil {
		return Checksum{}, err
	}
	if err := expectUniversal(sequence, TagSequence, true, "Checksum"); err != nil {
		return Checksum{}, err
	}
	cursor := &sequenceCursor{data: sequence.Content}
	checksumType, _, err := readContextInt(cursor, 0, true, "Checksum.cksumtype")
	if err != nil {
		return Checksum{}, err
	}
	value, _, err := readContextOctet(cursor, 1, true, "Checksum.checksum")
	if err != nil {
		return Checksum{}, err
	}
	if err := cursor.requireEnd("Checksum"); err != nil {
		return Checksum{}, err
	}
	result := Checksum{Type: checksumType, Value: value}
	return result, result.Validate()
}

type EncryptionKey struct {
	KeyType  int64
	KeyValue []byte
}

func (k EncryptionKey) Validate() error {
	if k.KeyType < math.MinInt32 || k.KeyType > math.MaxInt32 {
		return fmt.Errorf("kerberos: EncryptionKey: %w: keytype %d", ErrIntegerOutOfRange, k.KeyType)
	}
	return nil
}

func (k EncryptionKey) Encode() ([]byte, error) {
	if err := k.Validate(); err != nil {
		return nil, err
	}
	content := AppendContext(nil, 0, AppendInteger(nil, k.KeyType))
	content = AppendContext(content, 1, AppendOctetString(nil, k.KeyValue))
	return AppendSequence(nil, content), nil
}

func ParseEncryptionKey(data []byte) (EncryptionKey, error) {
	sequence, err := ReadOneTLV(data)
	if err != nil {
		return EncryptionKey{}, err
	}
	if err := expectUniversal(sequence, TagSequence, true, "EncryptionKey"); err != nil {
		return EncryptionKey{}, err
	}
	cursor := &sequenceCursor{data: sequence.Content}
	keyType, _, err := readContextInt(cursor, 0, true, "EncryptionKey.keytype")
	if err != nil {
		return EncryptionKey{}, err
	}
	keyValue, _, err := readContextOctet(cursor, 1, true, "EncryptionKey.keyvalue")
	if err != nil {
		return EncryptionKey{}, err
	}
	if err := cursor.requireEnd("EncryptionKey"); err != nil {
		return EncryptionKey{}, err
	}
	result := EncryptionKey{KeyType: keyType, KeyValue: keyValue}
	return result, result.Validate()
}
