package zcl

import "fmt"

// AttributeReport is one entry in a Report Attributes command (0x0a), or a
// generic attribute/value pair used elsewhere. A zero DataType with a nil Value
// represents the ZCL "no data reported" form (type id 0x00).
type AttributeReport struct {
	AttributeID uint16
	DataType    DataType
	Value       any
}

// DecodeAttributeReport decodes one report record from the head of buf and
// returns it with the number of bytes consumed. The declared data type drives
// every length decision, so a type whose value would overrun the remaining
// bytes fails with ErrLength/ErrTruncated rather than reading out of bounds.
func DecodeAttributeReport(buf []byte) (AttributeReport, int, error) {
	r := NewReader(buf)
	id, err := r.ReadUint16()
	if err != nil {
		return AttributeReport{}, 0, err
	}
	typeID, err := r.ReadUint8()
	if err != nil {
		return AttributeReport{}, 0, err
	}
	t := DataType(typeID)
	if !t.valid() {
		return AttributeReport{}, 0, fmt.Errorf("%w: attribute 0x%04x type 0x%02x",
			ErrUnknownType, id, typeID)
	}
	value, err := decodeValue(r, t, 0)
	if err != nil {
		return AttributeReport{}, 0, err
	}
	return AttributeReport{AttributeID: id, DataType: t, Value: value}, r.Pos(), nil
}

// DecodeAttributeReports decodes a sequence of report records that occupies the
// whole supplied payload. Trailing bytes are an error because they indicate a
// length/type mismatch that a passive decoder must surface rather than ignore.
func DecodeAttributeReports(buf []byte) ([]AttributeReport, error) {
	r := NewReader(buf)
	var reports []AttributeReport
	for r.Remaining() > 0 {
		report, err := decodeReportAt(r)
		if err != nil {
			return nil, err
		}
		reports = append(reports, report)
	}
	return reports, nil
}

func decodeReportAt(r *Reader) (AttributeReport, error) {
	id, err := r.ReadUint16()
	if err != nil {
		return AttributeReport{}, err
	}
	typeID, err := r.ReadUint8()
	if err != nil {
		return AttributeReport{}, err
	}
	t := DataType(typeID)
	if !t.valid() {
		return AttributeReport{}, fmt.Errorf("%w: attribute 0x%04x type 0x%02x",
			ErrUnknownType, id, typeID)
	}
	value, err := decodeValue(r, t, 0)
	if err != nil {
		return AttributeReport{}, err
	}
	return AttributeReport{AttributeID: id, DataType: t, Value: value}, nil
}

// EncodeAttributeReport serializes one report record.
func EncodeAttributeReport(w *Writer, report AttributeReport) error {
	if !report.DataType.valid() {
		return fmt.Errorf("%w: attribute 0x%04x type 0x%02x",
			ErrUnknownType, report.AttributeID, uint8(report.DataType))
	}
	w.WriteUint16(report.AttributeID)
	w.WriteUint8(uint8(report.DataType))
	return EncodeValue(w, report.DataType, report.Value)
}

// EncodeAttributeReports serializes a full report array.
func EncodeAttributeReports(w *Writer, reports []AttributeReport) error {
	for _, report := range reports {
		if err := EncodeAttributeReport(w, report); err != nil {
			return err
		}
	}
	return nil
}
