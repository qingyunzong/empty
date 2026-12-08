package nfs4

import (
	"fmt"

	"prescreen.local/ps-ffec415cd7/xdr"
)

// LayoutType is layouttype4.
type LayoutType uint32

const (
	LayoutNoLayout    LayoutType = 0
	LayoutNFSv41Files LayoutType = 1
	LayoutOSD2Objects LayoutType = 2
	LayoutBlockVolume LayoutType = 3
	LayoutFlexFiles   LayoutType = 4
)

// Known reports a layout type assigned by the published NFSv4 layout XDR.
// Vendor extension values may be carried as opaque bodies by callers using
// DecodeLayoutContentWithAllowedTypes; strict COMPOUND decoding uses Known.
func (t LayoutType) Known() bool {
	switch t {
	case LayoutNoLayout, LayoutNFSv41Files, LayoutOSD2Objects, LayoutBlockVolume, LayoutFlexFiles:
		return true
	default:
		return false
	}
}

// LayoutIOMode is layoutiomode4.
type LayoutIOMode uint32

const (
	LayoutIORead LayoutIOMode = 1
	LayoutIORW   LayoutIOMode = 2
	LayoutIOAny  LayoutIOMode = 3
)

// ValidForGetArgs reports modes legal in LAYOUTGET arguments. ANY is only for
// return/recall contexts.
func (m LayoutIOMode) ValidForGetArgs() bool {
	return m == LayoutIORead || m == LayoutIORW
}

// Valid reports all assigned layout I/O mode values.
func (m LayoutIOMode) Valid() bool { return m >= LayoutIORead && m <= LayoutIOAny }

// LayoutContent is layout_content4: a discriminator plus type-specific XDR
// bytes carried as an opaque body.
type LayoutContent struct {
	Type LayoutType
	Body []byte
}

// DecodeLayoutContent reads layout_content4 and rejects illegal discriminators.
// The Body slice aliases the input packet.
func DecodeLayoutContent(r *xdr.Reader) (LayoutContent, error) {
	return DecodeLayoutContentStrict(r, true)
}

// DecodeLayoutContentStrict reads layout_content4. When strictType is false,
// unknown vendor layout types are preserved with their bounded opaque body.
func DecodeLayoutContentStrict(r *xdr.Reader, strictType bool) (LayoutContent, error) {
	typeValue, err := r.ReadUint32()
	if err != nil {
		return LayoutContent{}, fmt.Errorf("decode layout type: %w", err)
	}
	layoutType := LayoutType(typeValue)
	if strictType && !layoutType.Known() {
		return LayoutContent{}, fmt.Errorf("layout type %d: %w", layoutType, ErrInvalidLayoutType)
	}
	body, err := r.ReadOpaque()
	if err != nil {
		return LayoutContent{}, fmt.Errorf("decode layout body for type %d: %w", layoutType, err)
	}
	return LayoutContent{Type: layoutType, Body: body}, nil
}

// EncodeXDR writes layout_content4.
func (c LayoutContent) EncodeXDR(w *xdr.Writer) error {
	w.WriteUint32(uint32(c.Type))
	return w.WriteOpaque(c.Body)
}

// Layout is layout4: the returned byte range, I/O mode, and layout content.
type Layout struct {
	Offset  uint64
	Length  uint64
	IOMode  LayoutIOMode
	Content LayoutContent
}

// DecodeLayout reads one layout4 value.
func DecodeLayout(r *xdr.Reader) (Layout, error) {
	var layout Layout
	offset, err := r.ReadUint64()
	if err != nil {
		return layout, fmt.Errorf("decode layout offset: %w", err)
	}
	length, err := r.ReadUint64()
	if err != nil {
		return layout, fmt.Errorf("decode layout length: %w", err)
	}
	modeValue, err := r.ReadUint32()
	if err != nil {
		return layout, fmt.Errorf("decode layout iomode: %w", err)
	}
	layout.IOMode = LayoutIOMode(modeValue)
	if !layout.IOMode.Valid() {
		return layout, fmt.Errorf("layout iomode %d: %w", modeValue, ErrInvalidLayoutMode)
	}
	content, err := DecodeLayoutContent(r)
	if err != nil {
		return layout, err
	}
	layout.Offset = offset
	layout.Length = length
	layout.Content = content
	return layout, nil
}

// EncodeXDR writes layout4.
func (l Layout) EncodeXDR(w *xdr.Writer) error {
	w.WriteUint64(l.Offset)
	w.WriteUint64(l.Length)
	w.WriteUint32(uint32(l.IOMode))
	return l.Content.EncodeXDR(w)
}

// DecodeLayoutArray reads a counted layout4 array with a safe element cap.
func DecodeLayoutArray(r *xdr.Reader, maxCount int) ([]Layout, error) {
	countValue, err := r.ReadUint32()
	if err != nil {
		return nil, err
	}
	count := int(countValue)
	if count > maxCount {
		return nil, fmt.Errorf("layout array count %d exceeds limit %d: %w", count, maxCount, xdr.ErrArrayLimit)
	}
	layouts := make([]Layout, 0, count)
	for i := 0; i < count; i++ {
		layout, err := DecodeLayout(r)
		if err != nil {
			return nil, fmt.Errorf("layout element %d: %w", i, err)
		}
		layouts = append(layouts, layout)
	}
	return layouts, nil
}

// LayoutGetArgs is LAYOUTGET4args (operation 71).
type LayoutGetArgs struct {
	Signal        bool
	StateID       StateID
	LayoutType    LayoutType
	IOMode        LayoutIOMode
	MaxCount      uint32
	ReturnOnClose AttributeBitmap
	Offset        uint64
	Length        uint64
	MinLength     uint64
}

// OpCode implements RequestOperation.
func (a *LayoutGetArgs) OpCode() OpCode { return OpLayoutGet }

// DecodeLayoutGetArgs reads the operation arguments after the union opcode.
func DecodeLayoutGetArgs(r *xdr.Reader) (*LayoutGetArgs, error) {
	args := &LayoutGetArgs{}
	signal, err := r.ReadBool()
	if err != nil {
		return nil, fmt.Errorf("decode LAYOUTGET signal: %w", err)
	}
	args.Signal = signal
	args.StateID, err = DecodeStateID(r)
	if err != nil {
		return nil, err
	}
	typeValue, err := r.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode LAYOUTGET type: %w", err)
	}
	args.LayoutType = LayoutType(typeValue)
	if !args.LayoutType.Known() {
		return nil, fmt.Errorf("LAYOUTGET layout type %d: %w", typeValue, ErrInvalidLayoutType)
	}
	modeValue, err := r.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode LAYOUTGET iomode: %w", err)
	}
	args.IOMode = LayoutIOMode(modeValue)
	if !args.IOMode.ValidForGetArgs() {
		return nil, fmt.Errorf("LAYOUTGET iomode %d: %w", modeValue, ErrInvalidLayoutMode)
	}
	args.MaxCount, err = r.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode LAYOUTGET maxcount: %w", err)
	}
	args.ReturnOnClose, err = DecodeAttributeBitmap(r)
	if err != nil {
		return nil, fmt.Errorf("decode LAYOUTGET return-on-close bitmap: %w", err)
	}
	if args.Offset, err = r.ReadUint64(); err != nil {
		return nil, fmt.Errorf("decode LAYOUTGET offset: %w", err)
	}
	if args.Length, err = r.ReadUint64(); err != nil {
		return nil, fmt.Errorf("decode LAYOUTGET length: %w", err)
	}
	if args.MinLength, err = r.ReadUint64(); err != nil {
		return nil, fmt.Errorf("decode LAYOUTGET minlength: %w", err)
	}
	return args, nil
}

// EncodeArgs implements RequestOperation.
func (a *LayoutGetArgs) EncodeArgs(w *xdr.Writer) error {
	if a == nil {
		return fmt.Errorf("nil LAYOUTGET arguments")
	}
	if !a.LayoutType.Known() {
		return fmt.Errorf("LAYOUTGET layout type %d: %w", a.LayoutType, ErrInvalidLayoutType)
	}
	if !a.IOMode.ValidForGetArgs() {
		return fmt.Errorf("LAYOUTGET iomode %d: %w", a.IOMode, ErrInvalidLayoutMode)
	}
	w.WriteBool(a.Signal)
	a.StateID.EncodeXDR(w)
	w.WriteUint32(uint32(a.LayoutType))
	w.WriteUint32(uint32(a.IOMode))
	w.WriteUint32(a.MaxCount)
	if err := a.ReturnOnClose.EncodeXDR(w); err != nil {
		return err
	}
	w.WriteUint64(a.Offset)
	w.WriteUint64(a.Length)
	w.WriteUint64(a.MinLength)
	return nil
}

// LayoutGetOK is LAYOUTGET4resok.
type LayoutGetOK struct {
	ReturnOnClose bool
	StateID       StateID
	Layout        Layout
}

// DecodeLayoutGetOK reads the success arm after the result status.
func DecodeLayoutGetOK(r *xdr.Reader) (*LayoutGetOK, error) {
	ok := &LayoutGetOK{}
	returnOnClose, err := r.ReadBool()
	if err != nil {
		return nil, fmt.Errorf("decode LAYOUTGET return_on_close: %w", err)
	}
	ok.ReturnOnClose = returnOnClose
	ok.StateID, err = DecodeStateID(r)
	if err != nil {
		return nil, err
	}
	layout, err := DecodeLayout(r)
	if err != nil {
		return nil, err
	}
	ok.Layout = layout
	return ok, nil
}

// EncodeOK writes the success arm after the result status.
func (o *LayoutGetOK) EncodeOK(w *xdr.Writer) error {
	if o == nil {
		return fmt.Errorf("nil LAYOUTGET success result")
	}
	w.WriteBool(o.ReturnOnClose)
	o.StateID.EncodeXDR(w)
	return o.Layout.EncodeXDR(w)
}

// LayoutTryLater is the optional boolean arm returned with
// NFS4ERR_LAYOUTTRYLATER.
type LayoutTryLater struct {
	WillSignalLayoutAvailable bool
}

// DecodeLayoutTryLater reads the error-specific boolean arm.
func DecodeLayoutTryLater(r *xdr.Reader) (*LayoutTryLater, error) {
	willSignal, err := r.ReadBool()
	if err != nil {
		return nil, fmt.Errorf("decode LAYOUTTRYLATER arm: %w", err)
	}
	return &LayoutTryLater{WillSignalLayoutAvailable: willSignal}, nil
}

// Encode writes the error-specific boolean arm.
func (l *LayoutTryLater) Encode(w *xdr.Writer) { w.WriteBool(l.WillSignalLayoutAvailable) }
