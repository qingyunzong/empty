package snmpv3

import "testing"

func FuzzDecodeMessage(f *testing.F) {
	f.Add(readTestdata(f, "bench-trap.der"))
	f.Add(readTestdata(f, "trap-v3.der"))
	f.Add(buildNestedSequences(256))
	f.Add([]byte{0x30, 0x00})
	f.Add([]byte{0x30, 0x80, 0x02, 0x01, 0x03, 0x00, 0x00})

	f.Fuzz(func(t *testing.T, data []byte) {
		message, err := DecodeMessage(data)
		if err != nil {
			if message != nil {
				t.Fatalf("DecodeMessage returned non-nil message with error %v", err)
			}
			return
		}
		if message == nil {
			t.Fatal("DecodeMessage returned nil message without error")
		}

		encoded, err := EncodeMessage(message)
		if err != nil {
			t.Fatalf("EncodeMessage decoded message: %v", err)
		}
		if _, err := DecodeMessage(encoded); err != nil {
			t.Fatalf("DecodeMessage re-encoded message: %v", err)
		}
	})
}

func FuzzDecodeVarBind(f *testing.F) {
	f.Add(mustHex(f, "30 10 06 08 2b 06 01 02 01 01 03 00 43 04 07 5b cd 15"))
	f.Add([]byte{0x30, 0x02, 0x06, 0x00})

	f.Fuzz(func(t *testing.T, data []byte) {
		binding, err := DecodeVarBind(data)
		if err != nil {
			return
		}
		encoded, err := EncodeVarBind(binding)
		if err != nil {
			t.Fatalf("EncodeVarBind decoded binding: %v", err)
		}
		if _, err := DecodeVarBind(encoded); err != nil {
			t.Fatalf("DecodeVarBind re-encoded binding: %v", err)
		}
	})
}

func FuzzDecodeValue(f *testing.F) {
	f.Add(mustHex(f, "46 09 00 80 00 00 00 00 00 00 00"))
	f.Add(mustHex(f, "40 04 c0 a8 01 0a"))
	f.Add([]byte{0x02, 0x01, 0x00})

	f.Fuzz(func(t *testing.T, data []byte) {
		value, err := DecodeValue(data)
		if err != nil {
			return
		}
		encoded, err := EncodeValue(value)
		if err != nil {
			t.Fatalf("EncodeValue decoded value: %v", err)
		}
		if _, err := DecodeValue(encoded); err != nil {
			t.Fatalf("DecodeValue re-encoded value: %v", err)
		}
	})
}

func FuzzDecodeOID(f *testing.F) {
	f.Add(mustHex(f, "06 08 2b 06 01 02 01 01 03 00"))
	f.Add([]byte{0x06, 0x01, 0x81})

	f.Fuzz(func(t *testing.T, data []byte) {
		oid, err := DecodeOID(data)
		if err != nil {
			return
		}
		encoded, err := encodeOIDTLV(oid)
		if err != nil {
			t.Fatalf("encode decoded OID: %v", err)
		}
		if _, err := DecodeOID(encoded); err != nil {
			t.Fatalf("decode re-encoded OID: %v", err)
		}
	})
}
