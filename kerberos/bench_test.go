package kerberos

import "testing"

func benchmarkAPREQBytes() []byte {
	data, err := sampleAPReq().Encode()
	if err != nil {
		panic(err)
	}
	return data
}

func benchmarkTicketBytes() []byte {
	data, err := sampleTicket().Encode()
	if err != nil {
		panic(err)
	}
	return data
}

func benchmarkAuthenticatorBytes() []byte {
	data, err := sampleAuthenticator().Encode()
	if err != nil {
		panic(err)
	}
	return data
}

func BenchmarkParseAPREQ(b *testing.B) {
	data := benchmarkAPREQBytes()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := ParseAPREQ(data); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkParseTicket(b *testing.B) {
	data := benchmarkTicketBytes()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := ParseTicket(data); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkParseAuthenticator(b *testing.B) {
	data := benchmarkAuthenticatorBytes()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := ParseAuthenticator(data); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkEncodeAPREQ(b *testing.B) {
	message := sampleAPReq()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := message.Encode(); err != nil {
			b.Fatal(err)
		}
	}
}

func compactAPREQBytes() []byte {
	message := APReq{
		PVNO:    5,
		MsgType: 14,
		Options: NewAPOptions(false, false, true),
		Ticket: Ticket{
			TktVNO:  5,
			Realm:   "EXAMPLE.COM",
			SName:   PrincipalName{NameType: 1, Components: []string{"HTTP", "svc"}},
			EncPart: EncryptedData{EType: 18, Cipher: []byte{1, 2, 3, 4}},
		},
		Authenticator: Authenticator{
			AuthenticatorVNO: 5,
			Realm:            "EXAMPLE.COM",
			CName:            PrincipalName{NameType: 1, Components: []string{"alice"}},
			CUSec:            1,
			CTime:            testTime(),
		},
	}
	data, err := message.Encode()
	if err != nil {
		panic(err)
	}
	return data
}

func BenchmarkParseAPREQCompact(b *testing.B) {
	data := compactAPREQBytes()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := ParseAPREQ(data); err != nil {
			b.Fatal(err)
		}
	}
}
