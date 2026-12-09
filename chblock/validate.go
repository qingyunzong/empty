package chblock

import (
	"bytes"
	"io"
)

// ValidateNative decodes a Native stream and returns its validation report.
func ValidateNative(r io.Reader, opts ...Option) (*Report, error) {
	block, err := DecodeNative(r, opts...)
	if err != nil {
		return nil, err
	}
	return block.Report(), nil
}

// ValidateNativeTCP decodes a Native TCP-prefixed stream and returns its report.
func ValidateNativeTCP(r io.Reader, opts ...Option) (*Report, error) {
	block, err := DecodeNativeTCP(r, opts...)
	if err != nil {
		return nil, err
	}
	return block.Report(), nil
}

// ValidateRowBinary decodes schema-driven RowBinary and returns its report.
func ValidateRowBinary(r io.Reader, schema []ColumnSpec, opts ...Option) (*Report, error) {
	block, err := DecodeRowBinary(r, schema, opts...)
	if err != nil {
		return nil, err
	}
	return block.Report(), nil
}

// ValidateRowBinaryWithNamesAndTypes decodes a self-describing RowBinary stream.
func ValidateRowBinaryWithNamesAndTypes(r io.Reader, opts ...Option) (*Report, error) {
	block, err := DecodeRowBinaryWithNamesAndTypes(r, opts...)
	if err != nil {
		return nil, err
	}
	return block.Report(), nil
}

// ValidateNativeBytes is the byte-slice convenience form of ValidateNative.
func ValidateNativeBytes(data []byte, opts ...Option) (*Report, error) {
	return ValidateNative(bytes.NewReader(data), opts...)
}

// ValidateNativeTCPBytes is the byte-slice convenience form of ValidateNativeTCP.
func ValidateNativeTCPBytes(data []byte, opts ...Option) (*Report, error) {
	return ValidateNativeTCP(bytes.NewReader(data), opts...)
}

// ValidateRowBinaryBytes is the byte-slice convenience form of ValidateRowBinary.
func ValidateRowBinaryBytes(data []byte, schema []ColumnSpec, opts ...Option) (*Report, error) {
	return ValidateRowBinary(bytes.NewReader(data), schema, opts...)
}

// ValidateRowBinaryWithNamesAndTypesBytes is the byte-slice convenience form.
func ValidateRowBinaryWithNamesAndTypesBytes(data []byte, opts ...Option) (*Report, error) {
	return ValidateRowBinaryWithNamesAndTypes(bytes.NewReader(data), opts...)
}

// DecodeFormat dispatches a supported format. RowBinary and
// RowBinaryWithNamesAndTypes use the supplied schema only for plain RowBinary.
func DecodeFormat(r io.Reader, format Format, schema []ColumnSpec, opts ...Option) (*Block, error) {
	switch format {
	case FormatNative:
		return DecodeNative(r, opts...)
	case FormatNativeTCP:
		return DecodeNativeTCP(r, opts...)
	case FormatRowBinary:
		return DecodeRowBinary(r, schema, opts...)
	case FormatRowBinaryWithNamesAndTypes:
		return DecodeRowBinaryWithNamesAndTypes(r, opts...)
	default:
		return nil, &ProtocolError{Code: CodeInvalidFormat, Format: format, Err: ErrInvalidFormat, Message: "unsupported format " + string(format)}
	}
}

// ValidateFormat dispatches validation for all supported formats.
func ValidateFormat(r io.Reader, format Format, schema []ColumnSpec, opts ...Option) (*Report, error) {
	block, err := DecodeFormat(r, format, schema, opts...)
	if err != nil {
		return nil, err
	}
	return block.Report(), nil
}
