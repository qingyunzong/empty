package tplcodec

// Visitor receives callbacks while one frame is decoded. Implementations must
// not retain the byte slices passed to OnField or OnVarField beyond the
// callback: the slices alias the decoder's internal buffer and are reused for
// the next frame.
//
// Embed NoopVisitor to implement only the callbacks of interest. All callback
// parameters are value types or backing-array slices, so the decode path
// performs no heap allocations.
type Visitor interface {
	OnMessage(t Template, schemaID, version uint16)
	OnField(f FieldSpec, data []byte)
	OnGroupStart(g GroupSpec, count uint32)
	OnGroupEnd(g GroupSpec)
	OnEntryStart(g GroupSpec, index uint32, blockLength uint16)
	OnEntryEnd(g GroupSpec, index uint32)
	OnVarField(f VarFieldSpec, data []byte)
}

// NoopVisitor provides no-op implementations of every Visitor callback.
type NoopVisitor struct{}

func (NoopVisitor) OnMessage(Template, uint16, uint16)     {}
func (NoopVisitor) OnField(FieldSpec, []byte)              {}
func (NoopVisitor) OnGroupStart(GroupSpec, uint32)         {}
func (NoopVisitor) OnGroupEnd(GroupSpec)                   {}
func (NoopVisitor) OnEntryStart(GroupSpec, uint32, uint16) {}
func (NoopVisitor) OnEntryEnd(GroupSpec, uint32)           {}
func (NoopVisitor) OnVarField(VarFieldSpec, []byte)        {}
