package snmpv3

import (
	"bytes"
	"encoding/hex"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
)

func readTestdata(t testing.TB, name string) []byte {
	t.Helper()
	data, err := os.ReadFile(filepath.Join("testdata", name))
	if err != nil {
		t.Fatalf("read %s: %v", name, err)
	}
	return data
}

func mustParseOID(t *testing.T, text string) OID {
	t.Helper()
	oid, err := ParseOID(text)
	if err != nil {
		t.Fatalf("ParseOID(%q): %v", text, err)
	}
	return oid
}

func mustOID(text string) OID {
	oid, err := ParseOID(text)
	if err != nil {
		panic(err)
	}
	return oid
}

func mustHex(t testing.TB, text string) []byte {
	t.Helper()
	clean := strings.NewReplacer(" ", "", "\n", "", "\t", "").Replace(text)
	data, err := hex.DecodeString(clean)
	if err != nil {
		t.Fatalf("decode hex %q: %v", text, err)
	}
	return data
}

func benchMessage() *Message {
	engineID := []byte{0x80, 0x00, 0x1F, 0x88, 0x80}
	return &Message{
		Version: 3,
		GlobalData: GlobalData{
			MessageID:     42,
			MaxSize:       65507,
			Flags:         FlagReportable,
			SecurityModel: SecurityModelUSM,
		},
		USM: USMSecurityParameters{
			EngineID:          engineID,
			EngineBoots:       12,
			EngineTime:        345,
			UserName:          []byte("viewer"),
			AuthParameters:    []byte{},
			PrivacyParameters: []byte{},
		},
		ScopedPDU: &ScopedPDU{
			ContextEngineID: engineID,
			ContextName:     []byte{},
			PDU: PDU{
				Type:      PDUTrapV2,
				RequestID: 77,
				VariableBindings: []VarBind{
					{
						Name:  mustOID("1.3.6.1.2.1.1.3.0"),
						Value: TimeTicksValue(123456789),
					},
					{
						Name:  mustOID("1.3.6.1.6.3.1.1.4.1.0"),
						Value: OIDValue(mustOID("1.3.6.1.6.3.1.1.5.3")),
					},
					{
						Name:  mustOID("1.3.6.1.2.1.1.1.0"),
						Value: OctetStringValue([]byte("Linux trap-host 5.10.0")),
					},
					{
						Name:  mustOID("1.3.6.1.2.1.1.4.0"),
						Value: IPAddressValue([4]byte{192, 168, 1, 10}),
					},
				},
			},
		},
	}
}

func TestDecodeRFC3412GoldenTrap(t *testing.T) {
	raw := readTestdata(t, "trap-v3.der")
	message, err := DecodeMessage(raw)
	if err != nil {
		t.Fatalf("DecodeMessage: %v", err)
	}
	if message.Version != 3 {
		t.Fatalf("Version = %d, want 3", message.Version)
	}
	if message.GlobalData.MessageID != 42 ||
		message.GlobalData.MaxSize != 65507 ||
		message.GlobalData.Flags != FlagReportable ||
		message.GlobalData.SecurityModel != SecurityModelUSM {
		t.Fatalf("unexpected global data: %+v", message.GlobalData)
	}
	if !message.GlobalData.Flags.Reportable() || message.GlobalData.Flags.Authenticated() || message.GlobalData.Flags.Private() {
		t.Fatalf("flag accessors wrong: %02x", message.GlobalData.Flags)
	}

	wantEngineID := []byte{0x80, 0x00, 0x1F, 0x88, 0x80}
	if !bytes.Equal(message.USM.EngineID, wantEngineID) {
		t.Fatalf("EngineID = %x", message.USM.EngineID)
	}
	if message.USM.EngineBoots != 12 || message.USM.EngineTime != 345 ||
		string(message.USM.UserName) != "viewer" {
		t.Fatalf("unexpected USM params: %+v", message.USM)
	}
	if message.ScopedPDU == nil {
		t.Fatal("ScopedPDU is nil")
	}
	scope := message.ScopedPDU
	if !bytes.Equal(scope.ContextEngineID, wantEngineID) || len(scope.ContextName) != 0 {
		t.Fatalf("bad context: engine=%x name=%x", scope.ContextEngineID, scope.ContextName)
	}
	pdu := scope.PDU
	if pdu.Type != PDUTrapV2 || pdu.RequestID != 77 || pdu.ErrorStatus != 0 || pdu.ErrorIndex != 0 {
		t.Fatalf("unexpected PDU: %+v", pdu)
	}
	if len(pdu.VariableBindings) != 13 {
		t.Fatalf("len(VariableBindings) = %d, want 13", len(pdu.VariableBindings))
	}

	checks := []struct {
		index int
		name  string
		check func(*testing.T, Value)
	}{
		{0, "1.3.6.1.2.1.1.3.0", func(t *testing.T, value Value) {
			if value.Type != ValueTimeTicks || value.Uint != 123456789 {
				t.Fatalf("TimeTicks = %+v", value)
			}
		}},
		{1, "1.3.6.1.6.3.1.1.4.1.0", func(t *testing.T, value Value) {
			oid, ok := value.AsOID()
			if !ok || oid.String() != "1.3.6.1.6.3.1.1.5.3" {
				t.Fatalf("trap OID value = %+v", value)
			}
		}},
		{2, "1.3.6.1.2.1.1.1.0", func(t *testing.T, value Value) {
			data, ok := value.AsBytes()
			if !ok || string(data) != "Linux trap-host 5.10.0" {
				t.Fatalf("sysDescr = %+v", value)
			}
		}},
		{3, "1.3.6.1.2.1.1.4.0", func(t *testing.T, value Value) {
			ip, ok := value.AsIP()
			if !ok || ip.String() != "192.168.1.10" {
				t.Fatalf("IpAddress = %+v", value)
			}
		}},
		{4, "1.3.6.1.2.1.1.5.0", func(t *testing.T, value Value) {
			if value.Type != ValueCounter32 || value.Uint != 0xFFFFFFFF {
				t.Fatalf("Counter32 high = %+v", value)
			}
		}},
		{5, "1.3.6.1.2.1.1.6.0", func(t *testing.T, value Value) {
			if value.Type != ValueGauge32 || value.Uint != 100 {
				t.Fatalf("Gauge32 = %+v", value)
			}
		}},
		{6, "1.3.6.1.2.1.1.7.0", func(t *testing.T, value Value) {
			if value.Type != ValueTimeTicks || value.Uint != 0xFFFFFFFF {
				t.Fatalf("TimeTicks max = %+v", value)
			}
		}},
		{7, "1.3.6.1.2.1.1.8.0", func(t *testing.T, value Value) {
			if value.Type != ValueCounter64 || value.Uint != 0x8000000000000000 {
				t.Fatalf("Counter64 high = %+v", value)
			}
		}},
		{8, "1.3.6.1.2.1.1.9.0", func(t *testing.T, value Value) {
			if value.Type != ValueCounter64 || value.Uint != 1234567890123 {
				t.Fatalf("Counter64 = %+v", value)
			}
		}},
		{9, "1.3.6.1.2.1.1.10.0", func(t *testing.T, value Value) {
			want := []byte{0x30, 0x03, 0x02, 0x01, 0x07}
			data, ok := value.AsBytes()
			if !ok || !bytes.Equal(data, want) {
				t.Fatalf("Opaque = %x", data)
			}
		}},
		{10, "1.3.6.1.2.1.1.11.0", func(t *testing.T, value Value) {
			if value.Type != ValueInteger || value.Int != -1 {
				t.Fatalf("Integer -1 = %+v", value)
			}
		}},
		{11, "1.3.6.1.2.1.1.12.0", func(t *testing.T, value Value) {
			if value.Type != ValueOctetString || len(value.Bytes) != 0 {
				t.Fatalf("empty OCTET STRING = %+v", value)
			}
		}},
		{12, "1.3.6.1.2.1.1.13.0", func(t *testing.T, value Value) {
			if value.Type != ValueNull {
				t.Fatalf("NULL = %+v", value)
			}
		}},
	}
	for _, check := range checks {
		binding := pdu.VariableBindings[check.index]
		if got := binding.Name.String(); got != check.name {
			t.Errorf("VB[%d] name = %q, want %q", check.index, got, check.name)
		}
		check.check(t, binding.Value)
	}

	encoded, err := EncodeMessage(message)
	if err != nil {
		t.Fatalf("EncodeMessage decoded golden: %v", err)
	}
	redecoded, err := DecodeMessage(encoded)
	if err != nil {
		t.Fatalf("Decode re-encoded golden: %v", err)
	}
	if len(redecoded.ScopedPDU.PDU.VariableBindings) != len(pdu.VariableBindings) {
		t.Fatalf("roundtrip binding count = %d", len(redecoded.ScopedPDU.PDU.VariableBindings))
	}
}

func TestEncodeBenchMatchesRFCGenerator(t *testing.T) {
	raw := readTestdata(t, "bench-trap.der")
	encoded, err := EncodeMessage(benchMessage())
	if err != nil {
		t.Fatalf("EncodeMessage: %v", err)
	}
	if !bytes.Equal(encoded, raw) {
		t.Fatalf("encoded bytes differ from RFC generator\n got: %x\nwant: %x", encoded, raw)
	}
}

func TestVarBindRoundTripEverySMIv2Type(t *testing.T) {
	oid := mustParseOID(t, "1.3.6.1.4.1.99999.1")
	values := []Value{
		IntegerValue(-2147483648),
		IntegerValue(2147483647),
		OctetStringValue([]byte("hello")),
		NullValue(),
		OIDValue(oid),
		IPAddressValue([4]byte{10, 0, 0, 1}),
		Counter32Value(0xFFFFFFFF),
		Gauge32Value(0x80000000),
		TimeTicksValue(12345),
		OpaqueValue([]byte{0x30, 0x02, 0x01, 0x01}),
		Counter64Value(0xFFFFFFFFFFFFFFFF),
		NoSuchObjectValue(),
		NoSuchInstanceValue(),
		EndOfMibViewValue(),
	}
	for i, value := range values {
		binding := VarBind{Name: oid, Value: value}
		raw, err := EncodeVarBind(binding)
		if err != nil {
			t.Fatalf("value %d encode: %v", i, err)
		}
		decoded, err := DecodeVarBind(raw)
		if err != nil {
			t.Fatalf("value %d (type %#02x) decode %x: %v", i, byte(value.Type), raw, err)
		}
		if !decoded.Name.Equal(oid) {
			t.Fatalf("value %d OID = %v", i, decoded.Name)
		}
		if !valuesEqual(decoded.Value, value) {
			t.Fatalf("value %d roundtrip mismatch:\n got %+v\nwant %+v", i, decoded.Value, value)
		}
	}
}

func valuesEqual(got, want Value) bool {
	if got.Type != want.Type || got.Int != want.Int || got.Uint != want.Uint {
		return false
	}
	if !bytes.Equal(got.Bytes, want.Bytes) {
		return false
	}
	return reflect.DeepEqual(got.OID, want.OID)
}

func TestOIDCanonicalVectors(t *testing.T) {
	raw := mustHex(t, "06 08 2b 06 01 02 01 01 03 00")
	oid, err := DecodeOID(raw)
	if err != nil {
		t.Fatalf("DecodeOID: %v", err)
	}
	if want := "1.3.6.1.2.1.1.3.0"; oid.String() != want {
		t.Fatalf("OID = %q, want %q", oid.String(), want)
	}
	encoded, err := encodeOIDTLV(oid)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(encoded, raw) {
		t.Fatalf("OID re-encode = %x, want %x", encoded, raw)
	}

	big, err := ParseOID("2.999.18446744073709551615.7")
	if err != nil {
		t.Fatalf("ParseOID big: %v", err)
	}
	bigDER, err := encodeOIDTLV(big)
	if err != nil {
		t.Fatalf("EncodeOID big: %v", err)
	}
	decodedBig, err := DecodeOID(bigDER)
	if err != nil {
		t.Fatalf("DecodeOID big: %v", err)
	}
	if !decodedBig.Equal(big) {
		t.Fatalf("big OID roundtrip = %v", decodedBig)
	}
}

func TestMalformedTLVRejectedWithoutPanic(t *testing.T) {
	cases := []struct {
		name   string
		data   string
		decode func([]byte) error
		want   error
	}{
		{"empty message", "", func(b []byte) error { _, err := DecodeMessage(b); return err }, ErrTruncated},
		{"truncated sequence", "30 0a 02 01 03", func(b []byte) error { _, err := DecodeMessage(b); return err }, ErrLengthTooLarge},
		{"indefinite outer", "30 80 02 01 03 00 00", func(b []byte) error { _, err := DecodeMessage(b); return err }, ErrIndefiniteLength},
		{"length over 64 bits", "30 89 01 02 03 04 05 06 07 08 09", func(b []byte) error { _, err := DecodeMessage(b); return err }, ErrLengthOverflow},
		{"noncanonical length", "30 81 00", func(b []byte) error { _, err := DecodeMessage(b); return err }, ErrNonCanonicalLength},
		{"trailing bytes", "30 00 00", func(b []byte) error { _, err := DecodeMessage(b); return err }, ErrTrailingData},
		{"noncanonical integer", "02 02 00 01", func(b []byte) error { _, err := DecodeValue(b); return err }, ErrNonCanonicalInteger},
		{"nonminimal negative integer", "02 03 ff ff 01", func(b []byte) error { _, err := DecodeValue(b); return err }, ErrNonCanonicalInteger},
		{"truncated integer content", "02 02 01", func(b []byte) error { _, err := DecodeValue(b); return err }, ErrLengthTooLarge},
		{"noncanonical OID leading zero group", "06 02 80 01", func(b []byte) error { _, err := DecodeOID(b); return err }, ErrNonCanonicalInteger},
		{"truncated OID continuation", "06 01 81", func(b []byte) error { _, err := DecodeOID(b); return err }, ErrTruncated},
		{"OID subidentifier overflow", "06 0a ff ff ff ff ff ff ff ff ff 7f", func(b []byte) error { _, err := DecodeOID(b); return err }, ErrIntegerOverflow},
		{"invalid IpAddress length", "40 03 c0 a8 01", func(b []byte) error { _, err := DecodeValue(b); return err }, ErrInvalidValue},
		{"noncanonical Counter32 leading zeros", "41 02 00 01", func(b []byte) error { _, err := DecodeValue(b); return err }, ErrNonCanonicalInteger},
		{"indefinite octet string", "04 80 01 02 00 00", func(b []byte) error { _, err := DecodeValue(b); return err }, ErrIndefiniteLength},
		{"null with content", "05 01 00", func(b []byte) error { _, err := DecodeValue(b); return err }, ErrInvalidValue},
		{"high tag number form", "7f 00", func(b []byte) error { _, err := DecodeValue(b); return err }, ErrInvalidTag},
		{"VarBind missing value", "30 07 06 05 2b 06 01 02 01", func(b []byte) error { _, err := DecodeVarBind(b); return err }, ErrTruncated},
		{"unknown PDU tag", "a9 00", func(b []byte) error { _, err := DecodePDU(b); return err }, ErrInvalidPDUType},
		{"multi-byte tag", "1f 00", func(b []byte) error { _, err := DecodeValue(b); return err }, ErrInvalidTag},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			data := mustHex(t, tc.data)
			err := tc.decode(data)
			if err == nil {
				t.Fatalf("expected error wrapping %v", tc.want)
			}
			if !errors.Is(err, tc.want) {
				t.Fatalf("error = %v; want errors.Is %v", err, tc.want)
			}
		})
	}
}

func TestWrongSNMPVersionRejected(t *testing.T) {
	raw := append([]byte(nil), readTestdata(t, "bench-trap.der")...)
	raw[5] = 2
	_, err := DecodeMessage(raw)
	if !errors.Is(err, ErrUnsupportedVersion) {
		t.Fatalf("err = %v, want ErrUnsupportedVersion", err)
	}
}

func TestDeepNestedSequencesRejectedBounded(t *testing.T) {
	for _, depth := range []int{1, 64, 1024, 100000} {
		raw := buildNestedSequences(depth)
		message, err := DecodeMessage(raw)
		if err == nil {
			t.Fatalf("depth %d was accepted: %+v", depth, message)
		}
		if message != nil {
			t.Fatalf("depth %d returned non-nil message with error", depth)
		}
		t.Logf("depth=%d bytes=%d rejected: %v", depth, len(raw), err)
	}
}

func TestEncryptedChoiceIsPreserved(t *testing.T) {
	encrypted := []byte("ciphertext")
	message := &Message{
		Version:      3,
		GlobalData:   benchMessage().GlobalData,
		USM:          benchMessage().USM,
		Encrypted:    true,
		EncryptedPDU: encrypted,
	}
	raw, err := EncodeMessage(message)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := DecodeMessage(raw)
	if err != nil {
		t.Fatal(err)
	}
	if !decoded.Encrypted || !bytes.Equal(decoded.EncryptedPDU, encrypted) || decoded.ScopedPDU != nil {
		t.Fatalf("encrypted choice not preserved: %+v", decoded)
	}
}

func TestApplicationUnsignedWireDialects(t *testing.T) {
	standardPadded := mustHex(t, "41 02 00 80")
	value, err := DecodeValue(standardPadded)
	if err != nil {
		t.Fatalf("standard padded Counter32: %v", err)
	}
	if value.Type != ValueCounter32 || value.Uint != 128 {
		t.Fatalf("padded Counter32 = %+v", value)
	}

	compactRaw := mustHex(t, "41 04 ff ff ff ff")
	value, err = DecodeValue(compactRaw)
	if err != nil {
		t.Fatalf("compact Counter32: %v", err)
	}
	if value.Uint != 0xFFFFFFFF {
		t.Fatalf("compact Counter32 = %+v", value)
	}

	encoded, err := EncodeValue(Counter32Value(0xFFFFFFFF))
	if err != nil {
		t.Fatal(err)
	}
	if want := "410500ffffffff"; hex.EncodeToString(encoded) != want {
		t.Fatalf("canonical Counter32 encode = %s, want %s", hex.EncodeToString(encoded), want)
	}
}
