package kerberos

import (
	"bytes"
	"errors"
	"reflect"
	"testing"
	"time"
)

func testTime() time.Time {
	return time.Date(2026, time.December, 9, 3, 30, 15, 0, time.UTC)
}

func sampleTicket() Ticket {
	return Ticket{
		TktVNO: 5,
		Realm:  "EXAMPLE.COM",
		SName: PrincipalName{
			NameType:   1,
			Components: []string{"HTTP", "app.example.com"},
		},
		EncPart: EncryptedData{
			EType:   18,
			HasKVNO: true,
			KVNO:    4,
			Cipher:  bytes.Repeat([]byte{0xA5}, 32),
		},
	}
}

func sampleAuthenticator() Authenticator {
	return Authenticator{
		AuthenticatorVNO: 5,
		Realm:            "EXAMPLE.COM",
		CName: PrincipalName{
			NameType:   1,
			Components: []string{"alice", "EXAMPLE.COM"},
		},
		HasChecksum: true,
		Checksum: Checksum{
			Type:  16,
			Value: bytes.Repeat([]byte{0x11}, 12),
		},
		CUSec:     123456,
		CTime:     testTime(),
		HasSubKey: true,
		SubKey: EncryptionKey{
			KeyType:  18,
			KeyValue: bytes.Repeat([]byte{0x01}, 16),
		},
		HasSequenceNumber:    true,
		SequenceNumber:       42,
		HasAuthorizationData: true,
		AuthorizationData: AuthorizationData{
			{ADType: 1, ADData: []byte("AD-IF-RELEVANT")},
			{ADType: 128, ADData: bytes.Repeat([]byte{0x5a}, 64)},
		},
	}
}

func sampleAPReq() APReq {
	return APReq{
		PVNO:          5,
		MsgType:       14,
		Options:       NewAPOptions(false, false, true),
		Ticket:        sampleTicket(),
		Authenticator: sampleAuthenticator(),
	}
}

func mustEncode[T interface{ Encode() ([]byte, error) }](t *testing.T, value T) []byte {
	t.Helper()
	encoded, err := value.Encode()
	if err != nil {
		t.Fatalf("encode %T: %v", value, err)
	}
	return encoded
}

func concat(parts ...[]byte) []byte {
	var result []byte
	for _, part := range parts {
		result = append(result, part...)
	}
	return result
}

func TestAPReqRoundTrip(t *testing.T) {
	original := sampleAPReq()
	encoded := mustEncode(t, original)
	if encoded[0] != 0x6e {
		t.Fatalf("AP-REQ outer tag = 0x%02x, want 0x6e", encoded[0])
	}

	parsed, err := ParseAPREQ(encoded)
	if err != nil {
		t.Fatalf("ParseAPREQ: %v\nbytes=%x", err, encoded)
	}
	if !reflect.DeepEqual(original, parsed) {
		t.Fatalf("round-trip mismatch\noriginal=%#v\nparsed=%#v", original, parsed)
	}

	reencoded, err := parsed.Encode()
	if err != nil {
		t.Fatalf("re-encode parsed: %v", err)
	}
	if !bytes.Equal(encoded, reencoded) {
		t.Fatalf("canonical re-encoding differs\nfirst=%x\nsecond=%x", encoded, reencoded)
	}

	if parsed.Options.Bit(2) != true {
		t.Fatal("mutual-required bit was not restored")
	}
	if got := parsed.Ticket.SName.Components; !reflect.DeepEqual(got, []string{"HTTP", "app.example.com"}) {
		t.Fatalf("ticket components = %#v", got)
	}
	if len(parsed.Authenticator.AuthorizationData) != 2 {
		t.Fatalf("authorization entries = %d, want 2", len(parsed.Authenticator.AuthorizationData))
	}
	if parsed.Authenticator.CTime.Equal(testTime()) == false {
		t.Fatalf("ctime = %v, want %v", parsed.Authenticator.CTime, testTime())
	}
}

func TestTicketAndAuthenticatorRoundTrip(t *testing.T) {
	ticket := sampleTicket()
	ticketBytes := mustEncode(t, ticket)
	parsedTicket, err := ParseTicket(ticketBytes)
	if err != nil {
		t.Fatalf("ParseTicket: %v", err)
	}
	if !reflect.DeepEqual(ticket, parsedTicket) {
		t.Fatalf("ticket mismatch\n%#v\n%#v", ticket, parsedTicket)
	}
	if again := mustEncode(t, parsedTicket); !bytes.Equal(ticketBytes, again) {
		t.Fatal("ticket encoding is not canonical")
	}

	auth := sampleAuthenticator()
	authBytes := mustEncode(t, auth)
	parsedAuth, err := ParseAuthenticator(authBytes)
	if err != nil {
		t.Fatalf("ParseAuthenticator: %v", err)
	}
	if !reflect.DeepEqual(auth, parsedAuth) {
		t.Fatalf("authenticator mismatch\n%#v\n%#v", auth, parsedAuth)
	}
	if again := mustEncode(t, parsedAuth); !bytes.Equal(authBytes, again) {
		t.Fatal("authenticator encoding is not canonical")
	}
}

func TestParseMessageDispatchesApplicationTags(t *testing.T) {
	apReqBytes := mustEncode(t, sampleAPReq())
	message, err := ParseMessage(apReqBytes)
	if err != nil {
		t.Fatalf("ParseMessage AP-REQ: %v", err)
	}
	if message.Kind != MessageAPReq || message.APReq == nil {
		t.Fatalf("message = %#v", message)
	}

	ticketBytes := mustEncode(t, sampleTicket())
	message, err = ParseMessage(ticketBytes)
	if err != nil {
		t.Fatalf("ParseMessage Ticket: %v", err)
	}
	if message.Kind != MessageTicket || message.Ticket == nil {
		t.Fatalf("message = %#v", message)
	}
}

func TestStrictDERPrimitives(t *testing.T) {
	if _, err := DecodeBoolean([]byte{0x01}); !errors.Is(err, ErrInvalidBoolean) {
		t.Fatalf("boolean value 0x01 error = %v", err)
	}
	if _, err := DecodeBoolean([]byte{0x00, 0x00}); !errors.Is(err, ErrInvalidBoolean) {
		t.Fatalf("boolean length error = %v", err)
	}
	if value, err := DecodeBoolean([]byte{0xff}); err != nil || value != true {
		t.Fatalf("true boolean = %v, %v", value, err)
	}

	integerCases := []struct {
		name    string
		content []byte
		want    int64
		wantErr error
	}{
		{name: "positive", content: []byte{0x05}, want: 5},
		{name: "negative", content: []byte{0xff}, want: -1},
		{name: "needed leading zero", content: []byte{0x00, 0x80}, want: 128},
		{name: "redundant zero", content: []byte{0x00, 0x05}, wantErr: ErrNonMinimalInteger},
		{name: "redundant ff", content: []byte{0xff, 0xff}, wantErr: ErrNonMinimalInteger},
		{name: "empty", content: nil, wantErr: ErrInvalidInteger},
	}
	for _, tc := range integerCases {
		t.Run(tc.name, func(t *testing.T) {
			got, err := DecodeInteger(tc.content)
			if tc.wantErr != nil {
				if !errors.Is(err, tc.wantErr) {
					t.Fatalf("DecodeInteger error = %v, want %v", err, tc.wantErr)
				}
				return
			}
			if err != nil {
				t.Fatalf("DecodeInteger: %v", err)
			}
			if got != tc.want {
				t.Fatalf("DecodeInteger = %d, want %d", got, tc.want)
			}
		})
	}

	timeCases := []struct {
		name    string
		value   string
		wantErr error
	}{
		{name: "valid", value: "20261209033015Z"},
		{name: "missing z", value: "20261209033015", wantErr: ErrInvalidTime},
		{name: "lower z", value: "20261209033015z", wantErr: ErrInvalidTime},
		{name: "offset", value: "20261209033015+0800", wantErr: ErrInvalidTime},
		{name: "leap second", value: "20261209235960Z", wantErr: ErrInvalidTime},
		{name: "invalid february", value: "20230229000000Z", wantErr: ErrInvalidTime},
		{name: "leap february", value: "20240229000000Z"},
		{name: "bad hour", value: "20261209240000Z", wantErr: ErrInvalidTime},
	}
	for _, tc := range timeCases {
		t.Run(tc.name, func(t *testing.T) {
			_, err := DecodeGeneralizedTime([]byte(tc.value))
			if tc.wantErr != nil && !errors.Is(err, tc.wantErr) {
				t.Fatalf("DecodeGeneralizedTime error = %v, want %v", err, tc.wantErr)
			}
			if tc.wantErr == nil && err != nil {
				t.Fatalf("DecodeGeneralizedTime: %v", err)
			}
		})
	}
}

func TestDERLengthCanonicalization(t *testing.T) {
	indefinite := []byte{0x6e, 0x80}
	if _, err := ParseAPREQ(indefinite); !errors.Is(err, ErrIndefiniteLength) {
		t.Fatalf("indefinite length error = %v", err)
	}

	leadingZeroLength := []byte{0x30, 0x82, 0x00, 0x05, 0x01}
	if _, _, err := ReadTLV(leadingZeroLength, 0); !errors.Is(err, ErrNonMinimalLength) {
		t.Fatalf("leading zero length error = %v", err)
	}

	shortLengthInLongForm := []byte{0x30, 0x81, 0x7f}
	if _, _, err := ReadTLV(shortLengthInLongForm, 0); !errors.Is(err, ErrNonMinimalLength) {
		t.Fatalf("non-minimal short length error = %v", err)
	}

	valid := mustEncode(t, sampleAPReq())
	withTrailing := append(append([]byte(nil), valid...), 0x00)
	if _, err := ParseAPREQ(withTrailing); !errors.Is(err, ErrTrailingBytes) {
		t.Fatalf("trailing bytes error = %v", err)
	}
}

func TestPrincipalNameRejectsEmptyAndControlComponents(t *testing.T) {
	emptyComponent := AppendSequence(nil,
		concat(
			AppendContext(nil, 0, AppendInteger(nil, 1)),
			AppendContext(nil, 1, AppendSequence(nil, AppendGeneralString(nil, ""))),
		))
	if _, err := ParsePrincipalName(emptyComponent); !errors.Is(err, ErrInvalidPrincipal) {
		t.Fatalf("empty component error = %v", err)
	}

	zeroComponents := AppendSequence(nil,
		concat(
			AppendContext(nil, 0, AppendInteger(nil, 1)),
			AppendContext(nil, 1, AppendSequence(nil, nil)),
		))
	if _, err := ParsePrincipalName(zeroComponents); !errors.Is(err, ErrInvalidPrincipal) {
		t.Fatalf("zero components error = %v", err)
	}

	newlineComponent := AppendSequence(nil,
		concat(
			AppendContext(nil, 0, AppendInteger(nil, 1)),
			AppendContext(nil, 1, AppendSequence(nil, AppendGeneralString(nil, "alice\nadmin"))),
		))
	if _, err := ParsePrincipalName(newlineComponent); !errors.Is(err, ErrInvalidString) {
		t.Fatalf("newline component error = %v", err)
	}

	nonASCII := AppendSequence(nil,
		concat(
			AppendContext(nil, 0, AppendInteger(nil, 1)),
			AppendContext(nil, 1, AppendSequence(nil, AppendGeneralString(nil, "caf\u00e9"))),
		))
	if _, err := ParsePrincipalName(nonASCII); !errors.Is(err, ErrInvalidString) {
		t.Fatalf("non-IA5 component error = %v", err)
	}
}

func TestApplicationTagTamperingAndFieldOrder(t *testing.T) {
	valid := mustEncode(t, sampleAPReq())
	for _, tag := range []byte{0x61, 0x62, 0x6c, 0x6a} {
		tampered := append([]byte(nil), valid...)
		tampered[0] = tag
		if _, err := ParseAPREQ(tampered); !errors.Is(err, ErrUnexpectedTag) {
			t.Fatalf("outer tag 0x%02x error = %v", tag, err)
		}
	}

	unsorted := []byte{
		0x6e, 0x0c,
		0x30, 0x0a,
		0xa1, 0x03, 0x02, 0x01, 0x0e,
		0xa0, 0x03, 0x02, 0x01, 0x05,
	}
	if _, err := ParseAPREQ(unsorted); !errors.Is(err, ErrUnexpectedTag) {
		t.Fatalf("unsorted fields error = %v", err)
	}

	unknownEntryField := AppendSequence(nil,
		concat(
			AppendContext(nil, 0, AppendInteger(nil, 1)),
			AppendContext(nil, 1, AppendOctetString(nil, []byte("data"))),
			AppendContext(nil, 2, AppendOctetString(nil, []byte("unknown"))),
		))
	if _, err := ParseAuthorizationEntry(unknownEntryField); !errors.Is(err, ErrUnexpectedTag) {
		t.Fatalf("unknown authorization field error = %v", err)
	}
}

func TestMalformedInputsDoNotPanic(t *testing.T) {
	inputs := [][]byte{
		nil,
		{},
		{0x6e},
		{0x6e, 0x82, 0x01},
		{0x6e, 0x05, 0x30, 0x03, 0xa0},
		{0x30, 0x00},
		{0x61, 0x00},
		{0x62, 0x02, 0x30, 0x00},
		bytes.Repeat([]byte{0xff}, 4096),
	}
	for i, input := range inputs {
		func() {
			defer func() {
				if recovered := recover(); recovered != nil {
					t.Fatalf("input %d caused panic: %v", i, recovered)
				}
			}()
			_, _ = ParseAPREQ(input)
			_, _ = ParseTicket(input)
			_, _ = ParseAuthenticator(input)
			_, _ = ParsePrincipalName(input)
			_, _ = ParseAuthorizationData(input)
		}()
	}
}
