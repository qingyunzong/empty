// Package chblock provides a root import-path compatibility alias for the
// canonical streaming implementation in ./chblock. New gateway code should
// import prescreen.local/ps-ae45395211/chblock directly.
package chblock

import (
	"io"

	core "prescreen.local/ps-ae45395211/chblock"
)

type Code = core.Code
type Format = core.Format
type LCDialect = core.LCDialect
type Config = core.Config
type Options = core.Options
type Option = core.Option
type ValueKind = core.ValueKind
type MapEntry = core.MapEntry
type Value = core.Value
type Column = core.Column
type Block = core.Block
type BlockInfo = core.BlockInfo
type InfoField = core.InfoField
type ColumnSpec = core.ColumnSpec
type Report = core.Report
type ProtocolError = core.ProtocolError
type Error = core.Error
type TypeInfo = core.TypeInfo
type TypeKind = core.TypeKind
type OneByteReader = core.OneByteReader
type ChunkReader = core.ChunkReader
type BlockStream = core.BlockStream

const MaxVarUIntBytes = core.MaxVarUIntBytes

const (
	CodeOK                    = core.CodeOK
	CodeInvalidConfig         = core.CodeInvalidConfig
	CodeInvalidFormat         = core.CodeInvalidFormat
	CodeVarUInt               = core.CodeVarUInt
	CodeVarUIntTooLong        = core.CodeVarUIntTooLong
	CodeVarUIntOverflow       = core.CodeVarUIntOverflow
	CodeTruncated             = core.CodeTruncated
	CodeReader                = core.CodeReader
	CodeBudget                = core.CodeBudget
	CodeTooManyRows           = core.CodeTooManyRows
	CodeTooManyColumns        = core.CodeTooManyColumns
	CodeTooManyFields         = core.CodeTooManyFields
	CodeStringTooLarge        = core.CodeStringTooLarge
	CodeNameTooLarge          = core.CodeNameTooLarge
	CodeTypeTooLarge          = core.CodeTypeTooLarge
	CodeInvalidType           = core.CodeInvalidType
	CodeUnsupportedType       = core.CodeUnsupportedType
	CodeNestingTooDeep        = core.CodeNestingTooDeep
	CodeArrayOffset           = core.CodeArrayOffset
	CodeArrayCount            = core.CodeArrayCount
	CodeLowCardinalityVersion = core.CodeLowCardinalityVersion
	CodeLowCardinalityFlags   = core.CodeLowCardinalityFlags
	CodeLowCardinalityWidth   = core.CodeLowCardinalityWidth
	CodeLowCardinalityIndex   = core.CodeLowCardinalityIndex
	CodeLowCardinalityRows    = core.CodeLowCardinalityRows
	CodeBlockInfo             = core.CodeBlockInfo
	CodeEncode                = core.CodeEncode
)

const (
	FormatNative                     = core.FormatNative
	FormatNativeTCP                  = core.FormatNativeTCP
	FormatRowBinary                  = core.FormatRowBinary
	FormatRowBinaryWithNamesAndTypes = core.FormatRowBinaryWithNamesAndTypes
)

const (
	LCDialectCurrent = core.LCDialectCurrent
	LCDialectLegacy  = core.LCDialectLegacy
)

const (
	ValueNull  = core.ValueNull
	ValueUInt  = core.ValueUInt
	ValueInt   = core.ValueInt
	ValueFloat = core.ValueFloat
	ValueText  = core.ValueText
	ValueBytes = core.ValueBytes
	ValueArray = core.ValueArray
	ValueTuple = core.ValueTuple
	ValueMap   = core.ValueMap
)

const (
	KindUnknown        = core.KindUnknown
	KindNothing        = core.KindNothing
	KindUInt8          = core.KindUInt8
	KindUInt16         = core.KindUInt16
	KindUInt32         = core.KindUInt32
	KindUInt64         = core.KindUInt64
	KindUInt128        = core.KindUInt128
	KindUInt256        = core.KindUInt256
	KindInt8           = core.KindInt8
	KindInt16          = core.KindInt16
	KindInt32          = core.KindInt32
	KindInt64          = core.KindInt64
	KindInt128         = core.KindInt128
	KindInt256         = core.KindInt256
	KindFloat32        = core.KindFloat32
	KindFloat64        = core.KindFloat64
	KindBool           = core.KindBool
	KindString         = core.KindString
	KindFixedString    = core.KindFixedString
	KindArray          = core.KindArray
	KindNullable       = core.KindNullable
	KindLowCardinality = core.KindLowCardinality
	KindTuple          = core.KindTuple
	KindMap            = core.KindMap
)

var (
	ErrInvalidConfig         = core.ErrInvalidConfig
	ErrInvalidFormat         = core.ErrInvalidFormat
	ErrVarUInt               = core.ErrVarUInt
	ErrVarUIntTooLong        = core.ErrVarUIntTooLong
	ErrVarUIntOverflow       = core.ErrVarUIntOverflow
	ErrTruncated             = core.ErrTruncated
	ErrBudgetExceeded        = core.ErrBudgetExceeded
	ErrTooManyRows           = core.ErrTooManyRows
	ErrTooManyColumns        = core.ErrTooManyColumns
	ErrTooManyFields         = core.ErrTooManyFields
	ErrStringTooLarge        = core.ErrStringTooLarge
	ErrNameTooLarge          = core.ErrNameTooLarge
	ErrTypeTooLarge          = core.ErrTypeTooLarge
	ErrInvalidType           = core.ErrInvalidType
	ErrUnsupportedType       = core.ErrUnsupportedType
	ErrNestingTooDeep        = core.ErrNestingTooDeep
	ErrArrayOffset           = core.ErrArrayOffset
	ErrArrayCount            = core.ErrArrayCount
	ErrLowCardinalityVersion = core.ErrLowCardinalityVersion
	ErrLowCardinalityFlags   = core.ErrLowCardinalityFlags
	ErrLowCardinalityWidth   = core.ErrLowCardinalityWidth
	ErrLowCardinalityIndex   = core.ErrLowCardinalityIndex
	ErrLowCardinalityRows    = core.ErrLowCardinalityRows
	ErrBlockInfo             = core.ErrBlockInfo
	ErrEncode                = core.ErrEncode
)

func DefaultConfig() Config { return core.DefaultConfig() }

func WithMemoryBudget(bytes int64) Option { return core.WithMemoryBudget(bytes) }
func WithMaxRows(rows uint64) Option      { return core.WithMaxRows(rows) }
func WithMaxColumns(columns uint64) Option {
	return core.WithMaxColumns(columns)
}
func WithMaxNameLength(length int) Option      { return core.WithMaxNameLength(length) }
func WithMaxTypeLength(length int) Option      { return core.WithMaxTypeLength(length) }
func WithMaxStringBytes(bytes int64) Option    { return core.WithMaxStringBytes(bytes) }
func WithMaxDictionarySize(size uint64) Option { return core.WithMaxDictionarySize(size) }
func WithMaxArrayElements(count uint64) Option {
	return core.WithMaxArrayElements(count)
}
func WithMaxNestingDepth(depth int) Option   { return core.WithMaxNestingDepth(depth) }
func WithReaderBufferSize(size int) Option   { return core.WithReaderBufferSize(size) }
func WithLCDialect(dialect LCDialect) Option { return core.WithLCDialect(dialect) }
func WithCustomSerializationHeader() Option  { return core.WithCustomSerializationHeader() }
func WithStrictCanonicalVarUInt() Option     { return core.WithStrictCanonicalVarUInt() }

func DecodeVarUInt(p []byte) (uint64, int, error) { return core.DecodeVarUInt(p) }
func AppendVarUInt(dst []byte, v uint64) []byte   { return core.AppendVarUInt(dst, v) }
func PutVarUInt(buf []byte, v uint64) int         { return core.PutVarUInt(buf, v) }

func DecodeNative(r io.Reader, opts ...Option) (*Block, error) {
	return core.DecodeNative(r, opts...)
}
func DecodeNativeTCP(r io.Reader, opts ...Option) (*Block, error) {
	return core.DecodeNativeTCP(r, opts...)
}
func DecodeNativeWithConfig(r io.Reader, cfg Config, withBlockInfo bool) (*Block, error) {
	return core.DecodeNativeWithConfig(r, cfg, withBlockInfo)
}
func DecodeRowBinary(r io.Reader, schema []ColumnSpec, opts ...Option) (*Block, error) {
	return core.DecodeRowBinary(r, schema, opts...)
}
func DecodeRowBinaryWithNamesAndTypes(r io.Reader, opts ...Option) (*Block, error) {
	return core.DecodeRowBinaryWithNamesAndTypes(r, opts...)
}
func DecodeRowBinaryWithConfig(r io.Reader, schema []ColumnSpec, cfg Config) (*Block, error) {
	return core.DecodeRowBinaryWithConfig(r, schema, cfg)
}

func EncodeNative(b *Block, opts ...Option) ([]byte, error) { return core.EncodeNative(b, opts...) }
func EncodeNativeTCP(b *Block, opts ...Option) ([]byte, error) {
	return core.EncodeNativeTCP(b, opts...)
}
func EncodeRowBinary(b *Block, opts ...Option) ([]byte, error) {
	return core.EncodeRowBinary(b, opts...)
}
func EncodeRowBinaryWithNamesAndTypes(b *Block, opts ...Option) ([]byte, error) {
	return core.EncodeRowBinaryWithNamesAndTypes(b, opts...)
}
func WriteNative(w io.Writer, b *Block, opts ...Option) error {
	return core.WriteNative(w, b, opts...)
}
func WriteNativeTCP(w io.Writer, b *Block, opts ...Option) error {
	return core.WriteNativeTCP(w, b, opts...)
}
func WriteRowBinary(w io.Writer, b *Block, opts ...Option) error {
	return core.WriteRowBinary(w, b, opts...)
}
func WriteRowBinaryWithNamesAndTypes(w io.Writer, b *Block, opts ...Option) error {
	return core.WriteRowBinaryWithNamesAndTypes(w, b, opts...)
}

func ValidateNative(r io.Reader, opts ...Option) (*Report, error) {
	return core.ValidateNative(r, opts...)
}
func ValidateNativeTCP(r io.Reader, opts ...Option) (*Report, error) {
	return core.ValidateNativeTCP(r, opts...)
}
func ValidateRowBinary(r io.Reader, schema []ColumnSpec, opts ...Option) (*Report, error) {
	return core.ValidateRowBinary(r, schema, opts...)
}
func ValidateRowBinaryWithNamesAndTypes(r io.Reader, opts ...Option) (*Report, error) {
	return core.ValidateRowBinaryWithNamesAndTypes(r, opts...)
}
func ValidateNativeBytes(data []byte, opts ...Option) (*Report, error) {
	return core.ValidateNativeBytes(data, opts...)
}
func ValidateNativeTCPBytes(data []byte, opts ...Option) (*Report, error) {
	return core.ValidateNativeTCPBytes(data, opts...)
}
func ValidateRowBinaryBytes(data []byte, schema []ColumnSpec, opts ...Option) (*Report, error) {
	return core.ValidateRowBinaryBytes(data, schema, opts...)
}
func ValidateRowBinaryWithNamesAndTypesBytes(data []byte, opts ...Option) (*Report, error) {
	return core.ValidateRowBinaryWithNamesAndTypesBytes(data, opts...)
}
func DecodeFormat(r io.Reader, format Format, schema []ColumnSpec, opts ...Option) (*Block, error) {
	return core.DecodeFormat(r, format, schema, opts...)
}
func ValidateFormat(r io.Reader, format Format, schema []ColumnSpec, opts ...Option) (*Report, error) {
	return core.ValidateFormat(r, format, schema, opts...)
}
func NewNativeBlockStream(r io.Reader, opts ...Option) (*BlockStream, error) {
	return core.NewNativeBlockStream(r, opts...)
}
func NewNativeTCPBlockStream(r io.Reader, opts ...Option) (*BlockStream, error) {
	return core.NewNativeTCPBlockStream(r, opts...)
}
func AsProtocolError(err error) (*ProtocolError, bool) { return core.AsProtocolError(err) }
func IsCode(err error, code Code) bool                 { return core.IsCode(err, code) }
