package hessian

// Hessian 2.0 wire tags, taken verbatim from the Caucho Hessian 2.0
// serialization grammar.
const (
	tagBinaryChunk byte = 0x41 // 'A' non-final binary chunk, u16 byte length
	tagBinaryFinal byte = 0x42 // 'B' final binary chunk, u16 byte length
	tagClassDef    byte = 0x43 // 'C' class definition
	tagDouble      byte = 0x44 // 'D' 64-bit IEEE double
	tagFalse       byte = 0x46 // 'F'
	tagMapUntyped  byte = 0x48 // 'H' untyped map
	tagInt         byte = 0x49 // 'I' 32-bit signed integer
	tagDateMillis  byte = 0x4a // 64-bit millisecond UTC date
	tagDateMinutes byte = 0x4b // 32-bit minute UTC date
	tagLong        byte = 0x4c // 'L' 64-bit signed long
	tagMapTyped    byte = 0x4d // 'M' typed map, optional type string
	tagNull        byte = 0x4e // 'N'
	tagObject      byte = 0x4f // 'O' object instance with int class id
	tagRef         byte = 0x51 // 'Q' reference with int ref id
	tagStringChunk byte = 0x52 // 'R' non-final string chunk, u16 rune length
	tagStringFinal byte = 0x53 // 'S' final string chunk, u16 rune length
	tagTrue        byte = 0x54 // 'T'
	tagListVarU    byte = 0x55 // 'U' variable-length untyped list
	tagListVar     byte = 0x56 // 'V' variable-length list, optional type/length
	tagListFixT    byte = 0x57 // 'W' fixed-length typed list
	tagListFix     byte = 0x58 // 'X' fixed-length untyped list, int length
	tagLongInt     byte = 0x59 // 'Y' long encoded as 32-bit int
	tagEnd         byte = 0x5a // 'Z' terminator
	tagDoubleByte  byte = 0x5d // double stored as int8
	tagDoubleShort byte = 0x5e // double stored as int16
	tagDoubleFloat byte = 0x5f // double stored as IEEE-754 float32

	// Ranges.
	strCompactMax  byte = 0x1f // x00-x1f compact string, length 0-31
	binCompactBase byte = 0x20 // x20-x2f compact binary, length 0-15
	strShortBase   byte = 0x30 // x30-x33 short string
	strShortMax    byte = 0x33
	binShortBase   byte = 0x34 // x34-x37 short binary
	binShortMax    byte = 0x37
	long3Base      byte = 0x38 // x38-x3f three-octet compact long
	long3Max       byte = 0x3f
	int1Base       byte = 0x80 // x80-xbf one-octet compact int
	int1Max        byte = 0xbf
	int2Base       byte = 0xc0 // xc0-xcf two-octet compact int
	int2Max        byte = 0xcf
	int3Base       byte = 0xd0 // xd0-xd7 three-octet compact int
	int3Max        byte = 0xd7
	long1Base      byte = 0xd8 // xd8-xef one-octet compact long
	long1Max       byte = 0xef
	long2Base      byte = 0xf0 // xf0-xff two-octet compact long
	long2Max       byte = 0xff

	objectDirectBase  byte = 0x60 // x60-x6f object with direct class id
	objectDirectMax   byte = 0x6f
	listFixTDirect    byte = 0x70 // x70-x77 fixed typed list, direct length
	listFixTDirectMax byte = 0x77
	listFixDirect     byte = 0x78 // x78-x7f fixed untyped list, direct length
	listFixDirectMax  byte = 0x7f

	chunkMax = 1 << 16 // 65536, hard wire limit per chunk header
)

// Public tag aliases for callers that construct or inspect Hessian wire
// bytes directly (for example gateway probes or examples).
const (
	TagRef             = tagRef
	TagEnd             = tagEnd
	TagNull            = tagNull
	TagListFixDirect   = listFixDirect
	TagListFixTDirect  = listFixTDirect
	TagObjectDirectMin = objectDirectBase
	TagClassDef        = tagClassDef
)
