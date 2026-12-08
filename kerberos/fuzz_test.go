package kerberos

import (
	"bytes"
	"reflect"
	"testing"
)

func addFuzzSeeds(f *testing.F) {
	apReq, err := sampleAPReq().Encode()
	if err != nil {
		f.Fatal(err)
	}
	ticket, err := sampleTicket().Encode()
	if err != nil {
		f.Fatal(err)
	}
	authenticator, err := sampleAuthenticator().Encode()
	if err != nil {
		f.Fatal(err)
	}

	f.Add(apReq)
	f.Add(ticket)
	f.Add(authenticator)
	f.Add([]byte{0x6e, 0x80})
	f.Add([]byte{0x6e, 0x82, 0x00, 0x10})
	f.Add([]byte{0x30, 0x00})
	f.Add(bytes.Repeat([]byte{0xff}, 128))
}

func FuzzParseAPREQ(f *testing.F) {
	addFuzzSeeds(f)
	f.Fuzz(func(t *testing.T, data []byte) {
		message, err := ParseAPREQ(data)
		if err != nil {
			return
		}
		encoded, err := message.Encode()
		if err != nil {
			t.Fatalf("encode parsed AP-REQ: %v", err)
		}
		reparsed, err := ParseAPREQ(encoded)
		if err != nil {
			t.Fatalf("reparse encoded AP-REQ: %v\noriginal=%x\nencoded=%x", err, data, encoded)
		}
		if !reflect.DeepEqual(message, reparsed) {
			t.Fatalf("AP-REQ round-trip mismatch\nfirst=%#v\nsecond=%#v", message, reparsed)
		}
	})
}

func FuzzParseTicket(f *testing.F) {
	addFuzzSeeds(f)
	f.Fuzz(func(t *testing.T, data []byte) {
		ticket, err := ParseTicket(data)
		if err != nil {
			return
		}
		encoded, err := ticket.Encode()
		if err != nil {
			t.Fatalf("encode parsed Ticket: %v", err)
		}
		reparsed, err := ParseTicket(encoded)
		if err != nil {
			t.Fatalf("reparse encoded Ticket: %v\noriginal=%x\nencoded=%x", err, data, encoded)
		}
		if !reflect.DeepEqual(ticket, reparsed) {
			t.Fatalf("Ticket round-trip mismatch\nfirst=%#v\nsecond=%#v", ticket, reparsed)
		}
	})
}

func FuzzParseAuthenticator(f *testing.F) {
	addFuzzSeeds(f)
	f.Fuzz(func(t *testing.T, data []byte) {
		authenticator, err := ParseAuthenticator(data)
		if err != nil {
			return
		}
		encoded, err := authenticator.Encode()
		if err != nil {
			t.Fatalf("encode parsed Authenticator: %v", err)
		}
		reparsed, err := ParseAuthenticator(encoded)
		if err != nil {
			t.Fatalf("reparse encoded Authenticator: %v\noriginal=%x\nencoded=%x", err, data, encoded)
		}
		if !reflect.DeepEqual(authenticator, reparsed) {
			t.Fatalf("Authenticator round-trip mismatch\nfirst=%#v\nsecond=%#v", authenticator, reparsed)
		}
	})
}

func FuzzParsePrincipalName(f *testing.F) {
	principal, err := sampleAPReq().Ticket.SName.Encode()
	if err != nil {
		f.Fatal(err)
	}
	f.Add(principal)
	f.Add([]byte{0x30, 0x00})
	f.Fuzz(func(t *testing.T, data []byte) {
		name, err := ParsePrincipalName(data)
		if err != nil {
			return
		}
		encoded, err := name.Encode()
		if err != nil {
			t.Fatalf("encode PrincipalName: %v", err)
		}
		reparsed, err := ParsePrincipalName(encoded)
		if err != nil {
			t.Fatalf("reparse PrincipalName: %v", err)
		}
		if !reflect.DeepEqual(name, reparsed) {
			t.Fatalf("PrincipalName round-trip mismatch")
		}
	})
}

func FuzzParseAuthorizationData(f *testing.F) {
	authorization, err := sampleAuthenticator().AuthorizationData.Encode()
	if err != nil {
		f.Fatal(err)
	}
	f.Add(authorization)
	f.Add([]byte{0x30, 0x00})
	f.Fuzz(func(t *testing.T, data []byte) {
		entries, err := ParseAuthorizationData(data)
		if err != nil {
			return
		}
		encoded, err := AuthorizationData(entries).Encode()
		if err != nil {
			t.Fatalf("encode AuthorizationData: %v", err)
		}
		reparsed, err := ParseAuthorizationData(encoded)
		if err != nil {
			t.Fatalf("reparse AuthorizationData: %v", err)
		}
		if !reflect.DeepEqual(entries, reparsed) {
			t.Fatalf("AuthorizationData round-trip mismatch")
		}
	})
}
