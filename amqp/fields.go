package amqp

import "reflect"

// The helpers below read positional composite fields. An absent (nil/null)
// field leaves the destination untouched; a present field with an
// incompatible type is a protocol error.

func fieldAt(list List, i int) (any, bool) {
	if i >= len(list) {
		return nil, false
	}
	v := list[i]
	return v, v != nil
}

func asType[T any](v any, name string) (T, error) {
	var zero T
	t, ok := v.(T)
	if !ok {
		return zero, codecError("%s: expected %T, got %T", name, zero, v)
	}
	return t, nil
}

func fString(list List, i int, name string) (string, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return "", nil
	}
	return asType[string](v, name)
}

func fSymbol(list List, i int, name string) (Symbol, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return "", nil
	}
	return asType[Symbol](v, name)
}

func fBinary(list List, i int, name string) (Binary, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return nil, nil
	}
	return asType[Binary](v, name)
}

func fBool(list List, i int, name string) (bool, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return false, nil
	}
	return asType[bool](v, name)
}

func fUByte(list List, i int, name string) (UByte, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return 0, nil
	}
	return asType[UByte](v, name)
}

func fUShort(list List, i int, name string) (UShort, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return 0, nil
	}
	return asType[UShort](v, name)
}

func fUInt(list List, i int, name string) (UInt, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return 0, nil
	}
	return asType[UInt](v, name)
}

func fULong(list List, i int, name string) (ULong, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return 0, nil
	}
	return asType[ULong](v, name)
}

func fInt(list List, i int, name string) (Int, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return 0, nil
	}
	return asType[Int](v, name)
}

func fLong(list List, i int, name string) (Long, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return 0, nil
	}
	return asType[Long](v, name)
}

func fMap(list List, i int, name string) (Map, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return nil, nil
	}
	return asType[Map](v, name)
}

func fList(list List, i int, name string) (List, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return nil, nil
	}
	return asType[List](v, name)
}

func fArray(list List, i int, name string) (*Array, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return nil, nil
	}
	return asType[*Array](v, name)
}

func fUUID(list List, i int, name string) (UUID, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return UUID{}, nil
	}
	return asType[UUID](v, name)
}

func fTimestamp(list List, i int, name string) (Timestamp, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return Timestamp{}, nil
	}
	return asType[Timestamp](v, name)
}

func fComposite[T Unmarshaler](list List, i int, name string, makeT func() T) (T, error) {
	zero := makeT()
	v, ok := fieldAt(list, i)
	if !ok {
		var nilT T
		return nilT, nil
	}
	if t, ok := v.(T); ok {
		return t, nil
	}
	d, ok := v.(*Described)
	if !ok {
		return zero, codecError("%s: expected described type, got %T", name, v)
	}
	inner, ok := d.Value.(List)
	if !ok {
		return zero, codecError("%s: described value must be a list, got %T", name, d.Value)
	}
	if err := zero.UnmarshalAMQP(inner); err != nil {
		return zero, err
	}
	return zero, nil
}

func fDeliveryState(list List, i int, name string) (DeliveryState, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return nil, nil
	}
	if s, ok := v.(DeliveryState); ok {
		return s, nil
	}
	if d, ok := v.(*Described); ok {
		return &opaqueState{d}, nil
	}
	return nil, codecError("%s: expected delivery state, got %T", name, v)
}

// opaqueState wraps a described value with an unrecognized outcome
// descriptor so it still satisfies the DeliveryState interface.
type opaqueState struct{ d *Described }

func (o *opaqueState) Descriptor() ULong {
	if code, ok := o.d.Descriptor.(ULong); ok {
		return code
	}
	return 0
}

func (o *opaqueState) Fields() ([]any, error) { return nil, nil }
func (o *opaqueState) deliveryStateMarker()   {}

func (o *opaqueState) MarshalAMQP() ([]byte, error) {
	return MarshalValue(o.d)
}

// trimFields drops trailing unset (nil) fields before encoding.
func trimFields(fields []any) []any {
	end := len(fields)
	for end > 0 && isNilValue(fields[end-1]) {
		end--
	}
	return fields[:end]
}

func isNilValue(v any) bool {
	if v == nil {
		return true
	}
	rv := reflect.ValueOf(v)
	switch rv.Kind() {
	case reflect.Pointer, reflect.Interface, reflect.Map, reflect.Slice:
		return rv.IsNil()
	}
	return false
}

func fOptUInt(list List, i int, name string) (*UInt, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return nil, nil
	}
	u, err := asType[UInt](v, name)
	if err != nil {
		return nil, err
	}
	return &u, nil
}

func fOptULong(list List, i int, name string) (*ULong, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return nil, nil
	}
	u, err := asType[ULong](v, name)
	if err != nil {
		return nil, err
	}
	return &u, nil
}

func fSymbolArray(list List, i int, name string) ([]Symbol, error) {
	v, ok := fieldAt(list, i)
	if !ok {
		return nil, nil
	}
	arr, err := asType[*Array](v, name)
	if err != nil {
		return nil, err
	}
	out := make([]Symbol, 0, len(arr.Elements))
	for idx, el := range arr.Elements {
		s, err := asType[Symbol](el, name)
		if err != nil {
			return nil, codecError("%s: element %d is not a symbol", name, idx)
		}
		out = append(out, s)
	}
	return out, nil
}

func nilIfEmpty(s string) any {
	if s == "" {
		return nil
	}
	return s
}

func nilIfEmptyBinary(b Binary) any {
	if len(b) == 0 {
		return nil
	}
	return b
}

func nilIfZeroU(v UInt) any {
	if v == 0 {
		return nil
	}
	return v
}

func nilIfZeroU64(v ULong) any {
	if v == 0 {
		return nil
	}
	return v
}

func mapOrNil(m Map) any {
	if len(m) == 0 {
		return nil
	}
	return m
}

func symbolsOrNil(s []Symbol) any {
	if len(s) == 0 {
		return nil
	}
	els := make([]any, len(s))
	for i, sym := range s {
		els[i] = sym
	}
	return MustArray(els...)
}
