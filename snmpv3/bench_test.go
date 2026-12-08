package snmpv3

import (
	"os"
	"testing"
)

func BenchmarkTrapDecodeGolden(b *testing.B) {
	raw, err := os.ReadFile("testdata/bench-trap.der")
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(raw)))
	b.ReportAllocs()

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		message, err := DecodeMessage(raw)
		if err != nil {
			b.Fatalf("DecodeMessage: %v", err)
		}
		if len(message.ScopedPDU.PDU.VariableBindings) != 4 {
			b.Fatalf("bindings = %d", len(message.ScopedPDU.PDU.VariableBindings))
		}
	}
}

func BenchmarkTrapDecodeConstructed(b *testing.B) {
	raw, err := EncodeMessage(benchMessage())
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(raw)))
	b.ReportAllocs()

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		message, err := DecodeMessage(raw)
		if err != nil {
			b.Fatalf("DecodeMessage: %v", err)
		}
		if message.GlobalData.MessageID != 42 {
			b.Fatal("bad message id")
		}
	}
}

func BenchmarkVarBindDecode(b *testing.B) {
	binding := VarBind{
		Name:  mustOID("1.3.6.1.2.1.1.3.0"),
		Value: TimeTicksValue(123456789),
	}
	raw, err := EncodeVarBind(binding)
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(raw)))
	b.ReportAllocs()

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		decoded, err := DecodeVarBind(raw)
		if err != nil {
			b.Fatal(err)
		}
		if decoded.Value.Uint != 123456789 {
			b.Fatal("bad value")
		}
	}
}

func BenchmarkDeepNestingReject(b *testing.B) {
	raw := buildNestedSequences(100000)
	b.SetBytes(int64(len(raw)))
	b.ReportAllocs()

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := DecodeMessage(raw); err == nil {
			b.Fatal("deep nesting accepted")
		}
	}
}
