package sbe

import (
	"math"
)

// Reference FIX SBE-style market-data template used by the fast typed codec,
// benchmarks, and attack/concurrency tests.
const (
	MarketSchemaID     uint16 = 42
	MarketTemplateID   uint16 = 100
	MarketVersion      uint16 = 1
	MarketRootBlock           = 28
	MarketBooksOffset         = 24
	MarketBookBlock           = 28
	MarketLevelsOffset        = 24
	MarketLevelBlock          = 16
	MarketMaxBooks            = 16
	MarketMaxLevels           = 32
)

// QuoteLevel is one fixed 16-byte nested group entry. Price is the raw
// little-endian int64 price mantissa; Size is the raw uint64 quantity.
type QuoteLevel struct {
	Price int64
	Size  uint64
}

// MarketBook is one top-level Books group entry. Name aliases the input buffer
// during DecodeMarketInto and is valid as long as that buffer is retained.
type MarketBook struct {
	ID         uint32
	LastPrice  int64
	LastSize   uint64
	Flags      uint8
	Name       []byte
	LevelCount int
	Levels     [MarketMaxLevels]QuoteLevel
}

// MarketSnapshot is the bounded typed representation of MarketTemplateID.
type MarketSnapshot struct {
	Sequence    uint64
	TimestampNs uint64
	SymbolID    uint32
	State       uint8
	Flags       uint8
	Reserved    uint16
	Symbol      []byte
	BookCount   int
	Books       [MarketMaxBooks]MarketBook
}

// NewMarketSchema returns the compiled generic schema matching the typed
// market codec wire layout exactly.
func NewMarketSchema() *Schema {
	schema := NewSchema(MarketSchemaID, MarketVersion)
	template := NewTemplate(
		MarketTemplateID,
		MarketSnapshotTemplateName,
		[]Field{
			FieldDef("Sequence", 1, U64()),
			FieldDef("TimestampNs", 2, U64()),
			FieldDef("SymbolID", 3, U32()),
			FieldDef("State", 4, U8()),
			FieldDef("Flags", 5, U8()),
			FieldDef("Reserved", 6, U16()),
		},
		[]*Group{
			NewGroup("Books", 1001, Width16,
				[]Field{
					FieldDef("BookID", 101, U32()),
					FieldDef("LastPrice", 102, I64()),
					FieldDef("LastSize", 103, U64()),
					FieldDef("BookFlags", 104, U8()),
					FieldDef("Reserved", 105, Raw(3)),
				},
				[]*Group{
					NewGroup("Levels", 1002, Width16,
						[]Field{
							FieldDef("Price", 201, I64()),
							FieldDef("Size", 202, U64()),
						},
						nil,
						nil,
					),
				},
				[]VarData{VarDataDef("BookName", 106, Width16)},
			),
		},
		[]VarData{VarDataDef("Symbol", 9, Width32)},
	)
	if err := schema.Add(template); err != nil {
		panic(err)
	}
	return schema
}

// MarketSnapshotTemplateName is the stable template name.
const MarketSnapshotTemplateName = "MarketSnapshot"

// MarketSchema is the shared compiled schema for the reference template.
var MarketSchema = NewMarketSchema()

// MarketEncodedSize returns the exact frame length for snapshot.
func MarketEncodedSize(snapshot *MarketSnapshot) (int, error) {
	if snapshot == nil {
		return 0, violation(ErrInvalidArgument, CodeInvalidArgument, 0, "nil market snapshot")
	}
	if snapshot.BookCount < 0 || snapshot.BookCount > MarketMaxBooks {
		return 0, violation(ErrCapacity, CodeCapacity, 0, "BookCount %d outside [0,%d]", snapshot.BookCount, MarketMaxBooks)
	}
	total := HeaderSize + MarketRootBlock
	for bookIndex := 0; bookIndex < snapshot.BookCount; bookIndex++ {
		book := &snapshot.Books[bookIndex]
		if book.LevelCount < 0 || book.LevelCount > MarketMaxLevels {
			return 0, violation(ErrCapacity, CodeCapacity, 0, "book %d LevelCount %d outside [0,%d]", bookIndex, book.LevelCount, MarketMaxLevels)
		}
		if len(book.Name) > math.MaxUint16 {
			return 0, violation(ErrOverflow, CodeOverflow, 0, "book name length %d exceeds uint16", len(book.Name))
		}
		total += MarketBookBlock + book.LevelCount*MarketLevelBlock + 2 + len(book.Name)
	}
	if len(snapshot.Symbol) > math.MaxUint32 {
		return 0, violation(ErrOverflow, CodeOverflow, 0, "symbol length %d exceeds uint32", len(snapshot.Symbol))
	}
	total += 4 + len(snapshot.Symbol)
	if total < 0 {
		return 0, violation(ErrOverflow, CodeOverflow, 0, "encoded size overflow")
	}
	return total, nil
}

// AppendMarket appends the encoded snapshot to dst, growing it when necessary.
func AppendMarket(dst []byte, snapshot *MarketSnapshot) ([]byte, error) {
	size, err := MarketEncodedSize(snapshot)
	if err != nil {
		return dst, err
	}
	if cap(dst) < size {
		dst = make([]byte, 0, size)
	}
	dst = dst[:size]
	if err := EncodeMarket(dst, snapshot); err != nil {
		return dst, err
	}
	return dst, nil
}

// EncodeMarket writes the exact frame into dst. len(dst) must be at least the
// value returned by MarketEncodedSize.
func EncodeMarket(dst []byte, snapshot *MarketSnapshot) error {
	size, err := MarketEncodedSize(snapshot)
	if err != nil {
		return err
	}
	if len(dst) < size {
		return violation(ErrInvalidArgument, CodeInvalidArgument, len(dst), "destination has %d bytes, need %d", len(dst), size)
	}

	writeHeader(dst, Header{
		BlockLength: MarketRootBlock,
		TemplateID:  MarketTemplateID,
		SchemaID:    MarketSchemaID,
		Version:     MarketVersion,
	})

	root := HeaderSize
	putUint64(dst[root+0:], snapshot.Sequence)
	putUint64(dst[root+8:], snapshot.TimestampNs)
	putUint32(dst[root+16:], snapshot.SymbolID)
	dst[root+20] = snapshot.State
	dst[root+21] = snapshot.Flags
	putUint16(dst[root+22:], snapshot.Reserved)
	putUint16(dst[root+MarketBooksOffset:], MarketBookBlock)
	putUint16(dst[root+MarketBooksOffset+2:], uint16(snapshot.BookCount))

	pos := root + MarketRootBlock
	for bookIndex := 0; bookIndex < snapshot.BookCount; bookIndex++ {
		book := &snapshot.Books[bookIndex]
		bookStart := pos
		putUint32(dst[bookStart+0:], book.ID)
		putUint64(dst[bookStart+4:], uint64(book.LastPrice))
		putUint64(dst[bookStart+12:], book.LastSize)
		dst[bookStart+20] = book.Flags
		dst[bookStart+21] = 0
		dst[bookStart+22] = 0
		dst[bookStart+23] = 0
		putUint16(dst[bookStart+MarketLevelsOffset:], MarketLevelBlock)
		putUint16(dst[bookStart+MarketLevelsOffset+2:], uint16(book.LevelCount))
		pos += MarketBookBlock

		for levelIndex := 0; levelIndex < book.LevelCount; levelIndex++ {
			level := &book.Levels[levelIndex]
			putUint64(dst[pos+0:], uint64(level.Price))
			putUint64(dst[pos+8:], level.Size)
			pos += MarketLevelBlock
		}

		putUint16(dst[pos:], uint16(len(book.Name)))
		pos += 2
		copy(dst[pos:], book.Name)
		pos += len(book.Name)
	}

	putUint32(dst[pos:], uint32(len(snapshot.Symbol)))
	pos += 4
	copy(dst[pos:], snapshot.Symbol)
	pos += len(snapshot.Symbol)
	if pos != size {
		return violation(ErrOverflow, CodeOverflow, pos, "encoder position %d != size %d", pos, size)
	}
	return nil
}

type marketReader struct {
	buf []byte
	pos int
}

func (r *marketReader) need(n int) error {
	if n < 0 || r.pos < 0 || r.pos > len(r.buf) || n > len(r.buf)-r.pos {
		return violation(ErrTruncated, CodeTruncated, r.pos, "reader needs %d bytes, %d remain", n, max(0, len(r.buf)-r.pos))
	}
	return nil
}

func (r *marketReader) u8() (uint8, error) {
	if err := r.need(1); err != nil {
		return 0, err
	}
	value := r.buf[r.pos]
	r.pos++
	return value, nil
}

func (r *marketReader) u16() (uint16, error) {
	if err := r.need(2); err != nil {
		return 0, err
	}
	value := readUint16(r.buf[r.pos:])
	r.pos += 2
	return value, nil
}

func (r *marketReader) u32() (uint32, error) {
	if err := r.need(4); err != nil {
		return 0, err
	}
	value := readUint32(r.buf[r.pos:])
	r.pos += 4
	return value, nil
}

func (r *marketReader) u64() (uint64, error) {
	if err := r.need(8); err != nil {
		return 0, err
	}
	value := readUint64(r.buf[r.pos:])
	r.pos += 8
	return value, nil
}

func (r *marketReader) bytes(n int) ([]byte, error) {
	if err := r.need(n); err != nil {
		return nil, err
	}
	value := r.buf[r.pos : r.pos+n]
	r.pos += n
	return value, nil
}

// DecodeMarket decodes one exact MarketTemplateID frame into a value.
func DecodeMarket(buf []byte) (MarketSnapshot, error) {
	var snapshot MarketSnapshot
	if err := DecodeMarketInto(buf, &snapshot); err != nil {
		return MarketSnapshot{}, err
	}
	return snapshot, nil
}

// DecodeMarketInto decodes into a caller-owned snapshot, reusing its arrays.
// The Symbol and Book.Name slices alias buf.
func DecodeMarketInto(buf []byte, snapshot *MarketSnapshot) error {
	if snapshot == nil {
		return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "nil market snapshot")
	}
	if len(buf) < HeaderSize {
		return violation(ErrTruncated, CodeHeader, len(buf), "market header needs %d bytes", HeaderSize)
	}
	if _, err := VerifyFrame(buf, MarketSchema); err != nil {
		return err
	}
	header, err := ReadHeader(buf)
	if err != nil {
		return err
	}
	if header.SchemaID != MarketSchemaID || header.TemplateID != MarketTemplateID || header.Version != MarketVersion {
		return violation(ErrSchema, CodeSchema, 0, "not a MarketSnapshot v%d frame (schema=%d template=%d version=%d)", MarketVersion, header.SchemaID, header.TemplateID, header.Version)
	}
	if int(header.BlockLength) != MarketRootBlock {
		return violation(ErrBlockLength, CodeBlockLength, 0, "market root blockLength=%d contract=%d", header.BlockLength, MarketRootBlock)
	}

	*snapshot = MarketSnapshot{}
	reader := marketReader{buf: buf, pos: HeaderSize}

	if snapshot.Sequence, err = reader.u64(); err != nil {
		return err
	}
	if snapshot.TimestampNs, err = reader.u64(); err != nil {
		return err
	}
	if snapshot.SymbolID, err = reader.u32(); err != nil {
		return err
	}
	if snapshot.State, err = reader.u8(); err != nil {
		return err
	}
	if snapshot.Flags, err = reader.u8(); err != nil {
		return err
	}
	if snapshot.Reserved, err = reader.u16(); err != nil {
		return err
	}
	bookBlockLength, err := reader.u16()
	if err != nil {
		return err
	}
	bookCount, err := reader.u16()
	if err != nil {
		return err
	}
	if int(bookBlockLength) != MarketBookBlock {
		return violation(ErrBlockLength, CodeBlockLength, reader.pos-4, "Books blockLength=%d contract=%d", bookBlockLength, MarketBookBlock)
	}
	if int(bookCount) > MarketMaxBooks {
		return violation(ErrCapacity, CodeCapacity, reader.pos-2, "BookCount=%d exceeds typed capacity %d", bookCount, MarketMaxBooks)
	}
	snapshot.BookCount = int(bookCount)

	for bookIndex := 0; bookIndex < snapshot.BookCount; bookIndex++ {
		book := &snapshot.Books[bookIndex]
		if book.ID, err = reader.u32(); err != nil {
			return err
		}
		lastPriceBits, err := reader.u64()
		if err != nil {
			return err
		}
		book.LastPrice = int64(lastPriceBits)
		if book.LastSize, err = reader.u64(); err != nil {
			return err
		}
		if book.Flags, err = reader.u8(); err != nil {
			return err
		}
		if _, err = reader.bytes(3); err != nil {
			return err
		}
		levelBlockLength, err := reader.u16()
		if err != nil {
			return err
		}
		levelCount, err := reader.u16()
		if err != nil {
			return err
		}
		if int(levelBlockLength) != MarketLevelBlock {
			return violation(ErrBlockLength, CodeBlockLength, reader.pos-4, "Levels blockLength=%d contract=%d", levelBlockLength, MarketLevelBlock)
		}
		if int(levelCount) > MarketMaxLevels {
			return violation(ErrCapacity, CodeCapacity, reader.pos-2, "LevelCount=%d exceeds typed capacity %d", levelCount, MarketMaxLevels)
		}
		book.LevelCount = int(levelCount)

		for levelIndex := 0; levelIndex < book.LevelCount; levelIndex++ {
			level := &book.Levels[levelIndex]
			priceBits, err := reader.u64()
			if err != nil {
				return err
			}
			if level.Size, err = reader.u64(); err != nil {
				return err
			}
			level.Price = int64(priceBits)
		}

		nameLength, err := reader.u16()
		if err != nil {
			return err
		}
		book.Name, err = reader.bytes(int(nameLength))
		if err != nil {
			return err
		}
	}

	symbolLength, err := reader.u32()
	if err != nil {
		return err
	}
	symbolLengthInt, ok := uint64ToInt(uint64(symbolLength))
	if !ok {
		return violation(ErrOverflow, CodeOverflow, reader.pos-4, "symbol length %d exceeds address space", symbolLength)
	}
	snapshot.Symbol, err = reader.bytes(symbolLengthInt)
	if err != nil {
		return err
	}
	if reader.pos != len(buf) {
		return violation(ErrTrailing, CodeTrailing, reader.pos, "market frame has %d trailing bytes", len(buf)-reader.pos)
	}
	return nil
}
