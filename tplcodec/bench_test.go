package tplcodec_test

import (
	"testing"

	"prescreen.local/ps-f31adaf2ed/tplcodec"
)

type benchVisitor struct {
	tplcodec.NoopVisitor
	fields  int
	entries int
	vars    int
}

func (v *benchVisitor) OnField(tplcodec.FieldSpec, []byte) { v.fields++ }
func (v *benchVisitor) OnEntryStart(tplcodec.GroupSpec, uint32, uint16) {
	v.entries++
}
func (v *benchVisitor) OnVarField(tplcodec.VarFieldSpec, []byte) { v.vars++ }

func flatSchema() *tplcodec.Schema {
	schema := tplcodec.NewSchema(7)
	err := schema.Register(tplcodec.Template{
		ID:          200,
		Name:        "Flat",
		BlockLength: 16,
		Fields: []tplcodec.FieldSpec{
			{ID: 1, Name: "seq", Offset: 0, Type: tplcodec.TypeU64},
			{ID: 2, Name: "qty", Offset: 8, Type: tplcodec.TypeU32},
			{ID: 3, Name: "flags", Offset: 12, Type: tplcodec.TypeU16},
			{ID: 4, Name: "venue", Offset: 14, Type: tplcodec.TypeU8},
		},
		VarFields: []tplcodec.VarFieldSpec{
			{ID: 40, Name: "Symbol"},
			{ID: 41, Name: "Venue"},
		},
	})
	if err != nil {
		panic(err)
	}
	return schema
}

func TestDecodeAllocatesNothing(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(4, 3))
	d := tplcodec.NewDecoder(testSchema(), &benchVisitor{})

	allocs := testing.AllocsPerRun(100, func() {
		d.Reset()
		if _, err := d.Write(frame); err != nil {
			t.Fatalf("write: %v", err)
		}
		if !d.Next() {
			t.Fatalf("decode: %v", d.Err())
		}
	})
	if allocs != 0 {
		t.Fatalf("decode path allocated %.2f times per run, want 0", allocs)
	}
}

func BenchmarkDecodeFlat(b *testing.B) {
	body := make([]byte, 0, 16)
	body = putU64(body, 1)
	body = putU32(body, 2)
	body = putU16(body, 3)
	body = append(body, 4, 0) // U8 field plus one padding byte, BlockLength=16
	body = append(body, varField([]byte("AAPL"))...)
	body = append(body, varField([]byte("NASDAQ"))...)
	frame := buildFrame(7, 200, 1, body)

	d := tplcodec.NewDecoder(flatSchema(), &benchVisitor{})
	b.ReportAllocs()
	b.SetBytes(int64(len(frame)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d.Reset()
		if _, err := d.Write(frame); err != nil {
			b.Fatal(err)
		}
		if !d.Next() {
			b.Fatalf("decode: %v", d.Err())
		}
	}
}

func BenchmarkDecodeNestedGroups(b *testing.B) {
	frame := buildFrame(7, 100, 1, quoteBody(8, 4))
	d := tplcodec.NewDecoder(testSchema(), &benchVisitor{})
	b.ReportAllocs()
	b.SetBytes(int64(len(frame)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d.Reset()
		if _, err := d.Write(frame); err != nil {
			b.Fatal(err)
		}
		if !d.Next() {
			b.Fatalf("decode: %v", d.Err())
		}
	}
}

func BenchmarkDecodeByteWiseShards(b *testing.B) {
	frame := buildFrame(7, 100, 1, quoteBody(4, 2))
	d := tplcodec.NewDecoder(testSchema(), &benchVisitor{})
	b.ReportAllocs()
	b.SetBytes(int64(len(frame)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d.Reset()
		for j := 0; j < len(frame); j++ {
			if _, err := d.Write(frame[j : j+1]); err != nil {
				b.Fatal(err)
			}
		}
		if !d.Next() {
			b.Fatalf("decode: %v", d.Err())
		}
	}
}

func BenchmarkRejectHugeGroupCount(b *testing.B) {
	frame := buildFrame(7, 100, 1, quoteBody(1, 1))
	frame = mutate(frame, legsDimOffset()+2,
		byte(0xFF), byte(0xFF), byte(0xFF), byte(0x7F))
	d := tplcodec.NewDecoder(testSchema(), &benchVisitor{})
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d.Reset()
		if _, err := d.Write(frame); err != nil {
			b.Fatal(err)
		}
		if d.Next() {
			b.Fatal("corrupt frame decoded")
		}
	}
}
