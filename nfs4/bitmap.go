package nfs4

import (
	"fmt"

	"prescreen.local/ps-ffec415cd7/xdr"
)

// Attribute IDs used by the NFSv4 attribute bitmap. The values follow the
// NFSv4.0/v4.1/v4.2 wire assignments commonly used by gateway code.
const (
	AttrSupportedAttrs  uint32 = 0
	AttrType            uint32 = 1
	AttrChange          uint32 = 2
	AttrSize            uint32 = 3
	AttrLinkSupport     uint32 = 4
	AttrSymlinkSupport  uint32 = 5
	AttrNamedAttr       uint32 = 6
	AttrFSID            uint32 = 7
	AttrUniqueHandles   uint32 = 8
	AttrLeaseTime       uint32 = 9
	AttrRdattrError     uint32 = 10
	AttrACL             uint32 = 11
	AttrACLSupport      uint32 = 12
	AttrArchive         uint32 = 13
	AttrCansetTime      uint32 = 14
	AttrCaseInsensitive uint32 = 16
	AttrCasePreserving  uint32 = 17
	AttrChownRestricted uint32 = 18
	AttrFHExpireType    uint32 = 19
	AttrHomogeneous     uint32 = 20
	AttrMaxFileSize     uint32 = 21
	AttrMaxLink         uint32 = 22
	AttrMaxName         uint32 = 23
	AttrMaxRead         uint32 = 24
	AttrMaxWrite        uint32 = 25
	AttrMode            uint32 = 27
	AttrNoTrunc         uint32 = 28
	AttrNumLinks        uint32 = 29
	AttrOwner           uint32 = 30
	AttrOwnerGroup      uint32 = 31
	AttrRawDev          uint32 = 32
	AttrSpaceAvail      uint32 = 33
	AttrSpaceFree       uint32 = 34
	AttrSpaceTotal      uint32 = 35
	AttrSpaceUsed       uint32 = 36
	AttrTimeAccess      uint32 = 37
	AttrTimeMetadata    uint32 = 38
	AttrTimeModify      uint32 = 39
	AttrMountedOnFileID uint32 = 40
	AttrDirNotifDelay   uint32 = 41
	AttrChangePolicy    uint32 = 42
	AttrFSStatus        uint32 = 44
	AttrFSLayoutTypes   uint32 = 45
	AttrLayoutHint      uint32 = 46
	AttrLayoutParams    uint32 = 47
	AttrLayoutType      uint32 = 48
	AttrFSLocations     uint32 = 49
	AttrMDSThreshold    uint32 = 50
	AttrReadDirAttr     uint32 = 51
	AttrDACL            uint32 = 52
	AttrSACL            uint32 = 53
	AttrChangeAttrType  uint32 = 76
	AttrXAttrSupport    uint32 = 77
	AttrXAttrs          uint32 = 78
	AttrXAttr           uint32 = 79
	AttrSecLabel        uint32 = 80
	AttrSecLabelSupport uint32 = 81
)

// MaxBitmapWords bounds a bitmap4 array. Sixty-four words cover attribute
// numbers through 2047, far beyond assigned NFSv4.2 attributes.
const MaxBitmapWords = 64

// MaxAttributeID is the largest bit address representable by MaxBitmapWords.
const MaxAttributeID = MaxBitmapWords*32 - 1

// AttributeBitmap is an NFSv4 bitmap4: a counted array of big-endian uint32
// words. Bit N is set in word N/32 at bit N%32.
type AttributeBitmap []uint32

// DecodeAttributeBitmap reads and validates an attribute bitmap.
func DecodeAttributeBitmap(r *xdr.Reader) (AttributeBitmap, error) {
	words, err := r.ReadUint32Array(MaxBitmapWords)
	if err != nil {
		return nil, fmt.Errorf("decode attribute bitmap: %w", err)
	}
	return AttributeBitmap(words), nil
}

// EncodeXDR writes the bitmap as bitmap4.
func (b AttributeBitmap) EncodeXDR(w *xdr.Writer) error {
	if len(b) > MaxBitmapWords {
		return fmt.Errorf("attribute bitmap has %d words, limit %d: %w", len(b), MaxBitmapWords, xdr.ErrArrayLimit)
	}
	return w.WriteUint32Array([]uint32(b))
}

// Valid reports whether the bitmap length is within the protocol safety bound.
func (b AttributeBitmap) Valid() bool { return len(b) <= MaxBitmapWords }

// Has reports whether attribute id is selected. A high id in an absent word is
// simply false and never indexes beyond the slice.
func (b AttributeBitmap) Has(attribute uint32) bool {
	word := attribute >> 5
	if int(word) >= len(b) {
		return false
	}
	return b[word]&(uint32(1)<<(attribute&31)) != 0
}

// Set selects attribute. It expands the word slice only up to the fixed safe
// protocol bound and rejects impossible wire-derived high attribute numbers.
func (b *AttributeBitmap) Set(attribute uint32) error {
	if attribute > MaxAttributeID {
		return fmt.Errorf("attribute id %d exceeds maximum %d: %w", attribute, MaxAttributeID, xdr.ErrArrayLimit)
	}
	requiredWords := int(attribute>>5) + 1
	if requiredWords > MaxBitmapWords {
		return fmt.Errorf("attribute id %d requires %d words: %w", attribute, requiredWords, xdr.ErrArrayLimit)
	}
	if len(*b) < requiredWords {
		grown := make(AttributeBitmap, requiredWords)
		copy(grown, *b)
		*b = grown
	}
	(*b)[attribute>>5] |= uint32(1) << (attribute & 31)
	return nil
}

// Attributes returns all selected attribute IDs in ascending order.
func (b AttributeBitmap) Attributes() []uint32 {
	var selected []uint32
	for wordIndex, word := range b {
		for bit := 0; bit < 32; bit++ {
			if word&(uint32(1)<<uint(bit)) != 0 {
				selected = append(selected, uint32(wordIndex*32+bit))
			}
		}
	}
	return selected
}

// CommonAttributeBitmap returns the frequently requested file attributes used
// by a gateway health/metadata compound request.
func CommonAttributeBitmap() AttributeBitmap {
	var bitmap AttributeBitmap
	for _, attribute := range []uint32{
		AttrType, AttrChange, AttrSize, AttrFSID, AttrMode, AttrNumLinks,
		AttrOwner, AttrOwnerGroup, AttrRawDev, AttrSpaceUsed, AttrTimeAccess,
		AttrTimeModify, AttrFSLayoutTypes,
	} {
		_ = bitmap.Set(attribute)
	}
	return bitmap
}

// Fattr is NFSv4 fattr4: an attribute mask followed by opaque encoded values.
//
// Values aliases the packet. Decoding individual attributes can use the mask
// as a safe schema; this type preserves the complete nested XDR value blob.
type Fattr struct {
	Mask   AttributeBitmap
	Values []byte
}

// DecodeFattr reads a fattr4 structure.
func DecodeFattr(r *xdr.Reader) (*Fattr, error) {
	mask, err := DecodeAttributeBitmap(r)
	if err != nil {
		return nil, err
	}
	values, err := r.ReadOpaque()
	if err != nil {
		return nil, fmt.Errorf("decode fattr values: %w", err)
	}
	return &Fattr{Mask: mask, Values: values}, nil
}

// EncodeXDR writes a fattr4 structure.
func (f *Fattr) EncodeXDR(w *xdr.Writer) error {
	if f == nil {
		return fmt.Errorf("nil fattr")
	}
	if err := f.Mask.EncodeXDR(w); err != nil {
		return err
	}
	return w.WriteOpaque(f.Values)
}
