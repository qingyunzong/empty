package tplcodec_test

import (
	"encoding/binary"

	"prescreen.local/ps-f31adaf2ed/tplcodec"
)

func putU16(b []byte, v uint16) []byte {
	var tmp [2]byte
	binary.LittleEndian.PutUint16(tmp[:], v)
	return append(b, tmp[:]...)
}

func putU32(b []byte, v uint32) []byte {
	var tmp [4]byte
	binary.LittleEndian.PutUint32(tmp[:], v)
	return append(b, tmp[:]...)
}

func putU64(b []byte, v uint64) []byte {
	var tmp [8]byte
	binary.LittleEndian.PutUint64(tmp[:], v)
	return append(b, tmp[:]...)
}

// buildFrame wraps a template body in a complete wire frame.
func buildFrame(schemaID, templateID, version uint16, body []byte) []byte {
	total := tplcodec.FrameHeaderSize + len(body)
	frame := make([]byte, total)
	frame[0] = tplcodec.Preamble0
	frame[1] = tplcodec.Preamble1
	binary.LittleEndian.PutUint32(frame[2:], uint32(total))
	binary.LittleEndian.PutUint16(frame[6:], templateID)
	binary.LittleEndian.PutUint16(frame[8:], schemaID)
	binary.LittleEndian.PutUint16(frame[10:], version)
	copy(frame[14:], body)
	return frame
}

func dimHeader(blockLength int, count uint32) []byte {
	b := make([]byte, 0, tplcodec.DimensionHeaderSize)
	b = putU16(b, uint16(blockLength))
	b = putU32(b, count)
	return b
}

func varField(data []byte) []byte {
	b := make([]byte, 0, tplcodec.VarLengthSize+len(data))
	b = putU16(b, uint16(len(data)))
	b = append(b, data...)
	return b
}

// quoteBody builds the body of the shared test template:
// fixed 16 bytes, Legs group (each with nested Ticks group + Tag var), then
// root Symbol and Venue variable fields.
func quoteBody(legs, ticks int) []byte {
	body := make([]byte, 0, 64)
	body = putU64(body, 0x1122334455667788) // field 1 U64 @0
	body = putU32(body, 42)                 // field 2 U32 @8
	body = putU16(body, 7)                  // field 3 U16 @12
	body = append(body, 3)                  // field 4 U8  @14
	body = append(body, 0)                  // padding      @15

	body = append(body, dimHeader(8, uint32(legs))...)
	for leg := 0; leg < legs; leg++ {
		body = putU32(body, uint32(1000+leg)) // field 11
		body = putU32(body, uint32(leg))      // field 12
		body = append(body, dimHeader(4, uint32(ticks))...)
		for tick := 0; tick < ticks; tick++ {
			body = putU32(body, uint32(tick*7)) // field 21
		}
		body = append(body, varField([]byte{'T', 'A', 'G'})...) // field 30
	}

	body = append(body, varField([]byte("AAPL"))...)   // field 40
	body = append(body, varField([]byte("NASDAQ"))...) // field 41
	return body
}

func testSchema() *tplcodec.Schema {
	schema := tplcodec.NewSchema(7)
	tpl := tplcodec.Template{
		ID:          100,
		Name:        "Quote",
		BlockLength: 16,
		Fields: []tplcodec.FieldSpec{
			{ID: 1, Name: "seq", Offset: 0, Type: tplcodec.TypeU64},
			{ID: 2, Name: "qty", Offset: 8, Type: tplcodec.TypeU32},
			{ID: 3, Name: "flags", Offset: 12, Type: tplcodec.TypeU16},
			{ID: 4, Name: "venue", Offset: 14, Type: tplcodec.TypeU8},
		},
		Groups: []tplcodec.GroupSpec{{
			ID:          10,
			Name:        "Legs",
			BlockLength: 8,
			Fields: []tplcodec.FieldSpec{
				{ID: 11, Name: "legId", Offset: 0, Type: tplcodec.TypeU32},
				{ID: 12, Name: "legQty", Offset: 4, Type: tplcodec.TypeU32},
			},
			Groups: []tplcodec.GroupSpec{{
				ID:          20,
				Name:        "Ticks",
				BlockLength: 4,
				Fields: []tplcodec.FieldSpec{
					{ID: 21, Name: "tickPx", Offset: 0, Type: tplcodec.TypeU32},
				},
			}},
			VarFields: []tplcodec.VarFieldSpec{{ID: 30, Name: "Tag"}},
		}},
		VarFields: []tplcodec.VarFieldSpec{
			{ID: 40, Name: "Symbol"},
			{ID: 41, Name: "Venue"},
		},
	}
	if err := schema.Register(tpl); err != nil {
		panic(err)
	}
	return schema
}

// recordingVisitor counts callbacks and captures the latest scalar values.
type recordingVisitor struct {
	tplcodec.NoopVisitor
	messages    int
	fields      int
	groupStart  int
	groupEnd    int
	entries     int
	vars        int
	lastU64     uint64
	lastU32     uint32
	lastGroupID int
	lastVar     []byte
}

func (v *recordingVisitor) OnMessage(t tplcodec.Template, _, _ uint16) {
	v.messages++
}

func (v *recordingVisitor) OnField(f tplcodec.FieldSpec, data []byte) {
	v.fields++
	switch f.Type {
	case tplcodec.TypeU64:
		val, _ := tplcodec.UintScalar(f, data)
		v.lastU64 = val
	case tplcodec.TypeU32:
		val, _ := tplcodec.UintScalar(f, data)
		v.lastU32 = uint32(val)
	}
}

func (v *recordingVisitor) OnGroupStart(g tplcodec.GroupSpec, count uint32) {
	v.groupStart++
	v.lastGroupID = g.ID
	_ = count
}

func (v *recordingVisitor) OnGroupEnd(tplcodec.GroupSpec) { v.groupEnd++ }

func (v *recordingVisitor) OnEntryStart(tplcodec.GroupSpec, uint32, uint16) {
	v.entries++
}

func (v *recordingVisitor) OnEntryEnd(tplcodec.GroupSpec, uint32) {}

func (v *recordingVisitor) OnVarField(f tplcodec.VarFieldSpec, data []byte) {
	v.vars++
	v.lastVar = append(v.lastVar[:0], data...)
}
