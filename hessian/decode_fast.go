package hessian

import (
	"unicode/utf8"
)

// fastDecoder mirrors Decoder but produces pointer-light Values, keeping
// scalar leaves out of interface boxes. It shares the exact same security
// policy (bounds, depth, refs, cycles, class-def guards).
type fastDecoder struct {
	data []byte
	pos  int
	cfg  Config

	refs    []Value
	open    []bool
	classes []classDef
	depth   int
}

// DecodeValues decodes one top-level value using the allocation-sensitive
// compact representation. Reference identity, cycle rejection and every
// configured limit behave identically to Decode.
func (d *Decoder) DecodeValues() (Value, error) {
	fd := fastDecoder{
		data: d.data, pos: d.pos, cfg: d.cfg,
		refs: make([]Value, 0, 64), open: make([]bool, 0, 64),
		classes: d.classes,
	}
	var (
		v   Value
		err error
	)
	defer func() {
		if r := recover(); r != nil {
			err = decodeRecover(r)
		}
	}()
	v, err = fd.readValue()
	if err != nil {
		return Value{}, err
	}
	if !d.cfg.AllowTrailing && fd.pos != len(fd.data) {
		return Value{}, ErrTrailingData
	}
	d.pos = fd.pos
	return v, nil
}

// UnmarshalValues is the package-level convenience wrapper for DecodeValues.
func UnmarshalValues(data []byte) (Value, error) {
	dec := NewDecoder(data)
	return dec.DecodeValues()
}

func (d *fastDecoder) need(n int) error {
	if n < 0 || d.pos > len(d.data)-n {
		return ErrTruncated
	}
	return nil
}

func (d *fastDecoder) readTag() (byte, error) {
	if d.pos >= len(d.data) {
		return 0, ErrTruncated
	}
	t := d.data[d.pos]
	d.pos++
	return t, nil
}

func (d *fastDecoder) peekTag() (byte, bool) {
	if d.pos >= len(d.data) {
		return 0, false
	}
	return d.data[d.pos], true
}

func (d *fastDecoder) readUint16() (int, error) {
	if err := d.need(2); err != nil {
		return 0, err
	}
	v := int(d.data[d.pos])<<8 | int(d.data[d.pos+1])
	d.pos += 2
	return v, nil
}

func (d *fastDecoder) readRawInt32() (int32, error) {
	if err := d.need(4); err != nil {
		return 0, err
	}
	v := int32(d.data[d.pos])<<24 | int32(d.data[d.pos+1])<<16 |
		int32(d.data[d.pos+2])<<8 | int32(d.data[d.pos+3])
	d.pos += 4
	return v, nil
}

func (d *fastDecoder) readIntAfter(t byte) (int32, error) {
	switch {
	case t >= int1Base && t <= int1Max:
		return int32(t) - 0x90, nil
	case t >= int2Base && t <= int2Max:
		if err := d.need(1); err != nil {
			return 0, err
		}
		b := d.data[d.pos]
		d.pos++
		return int32(int16(t-int2Base)<<8|int16(b)) - 0x800, nil
	case t >= int3Base && t <= int3Max:
		if err := d.need(2); err != nil {
			return 0, err
		}
		v := int32(t-int3Base)<<16 | int32(d.data[d.pos])<<8 | int32(d.data[d.pos+1])
		d.pos += 2
		return v - 0x40000, nil
	case t == tagInt:
		return d.readRawInt32()
	default:
		return 0, ErrInvalidTag
	}
}

func (d *fastDecoder) readLongAfter(t byte) (int64, error) {
	switch {
	case t >= long1Base && t <= long1Max:
		return int64(t) - 0xe0, nil
	case t >= long2Base && t <= long2Max:
		if err := d.need(1); err != nil {
			return 0, err
		}
		b := d.data[d.pos]
		d.pos++
		return int64(int16(t-long2Base)<<8|int16(b)) - 0x800, nil
	case t >= long3Base && t <= long3Max:
		if err := d.need(2); err != nil {
			return 0, err
		}
		v := int64(int32(t-long3Base)<<16|int32(d.data[d.pos])<<8|int32(d.data[d.pos+1])) - 0x40000
		d.pos += 2
		return v, nil
	case t == tagLongInt:
		v, err := d.readRawInt32()
		return int64(v), err
	case t == tagLong:
		if err := d.need(8); err != nil {
			return 0, err
		}
		var v int64
		for i := 0; i < 8; i++ {
			v = v<<8 | int64(d.data[d.pos+i])
		}
		d.pos += 8
		return v, nil
	default:
		return 0, ErrInvalidTag
	}
}

func (d *fastDecoder) readDoubleAfter(t byte) (float64, error) {
	switch t {
	case 0x5b:
		return 0, nil
	case 0x5c:
		return 1, nil
	case tagDoubleByte:
		if err := d.need(1); err != nil {
			return 0, err
		}
		v := int8(d.data[d.pos])
		d.pos++
		return float64(v), nil
	case tagDoubleShort:
		if err := d.need(2); err != nil {
			return 0, err
		}
		v := int16(d.data[d.pos])<<8 | int16(d.data[d.pos+1])
		d.pos += 2
		return float64(v), nil
	case tagDoubleFloat:
		if err := d.need(4); err != nil {
			return 0, err
		}
		bits := uint32(d.data[d.pos])<<24 | uint32(d.data[d.pos+1])<<16 |
			uint32(d.data[d.pos+2])<<8 | uint32(d.data[d.pos+3])
		d.pos += 4
		return float64(float32FromBits(bits)), nil
	case tagDouble:
		if err := d.need(8); err != nil {
			return 0, err
		}
		var bits uint64
		for i := 0; i < 8; i++ {
			bits = bits<<8 | uint64(d.data[d.pos+i])
		}
		d.pos += 8
		return float64FromBits(bits), nil
	default:
		return 0, ErrInvalidTag
	}
}

func (d *fastDecoder) readDateAfter(t byte) (Value, error) {
	switch t {
	case tagDateMinutes:
		v, err := d.readRawInt32()
		if err != nil {
			return Value{}, err
		}
		return Value{kind: KindDate, i: int64(v) * 60000}, nil
	case tagDateMillis:
		if err := d.need(8); err != nil {
			return Value{}, err
		}
		var ms int64
		for i := 0; i < 8; i++ {
			ms = ms<<8 | int64(d.data[d.pos+i])
		}
		d.pos += 8
		return Value{kind: KindDate, i: ms}, nil
	default:
		return Value{}, ErrInvalidTag
	}
}

func (d *fastDecoder) readRuneSlice(runeCount int) ([]byte, error) {
	start := d.pos
	consumed := 0
	for consumed < runeCount {
		if d.pos >= len(d.data) {
			return nil, ErrTruncated
		}
		r, size := utf8.DecodeRune(d.data[d.pos:])
		if size == 0 || (r == utf8.RuneError && size == 1) {
			return nil, ErrInvalidUTF8
		}
		if d.pos+size > len(d.data) {
			return nil, ErrTruncated
		}
		d.pos += size
		consumed++
	}
	out := d.data[start:d.pos]
	if !utf8.Valid(out) {
		return nil, ErrInvalidUTF8
	}
	return out, nil
}

func (d *fastDecoder) readStringAfter(t byte) (string, error) {
	var buf []byte
	totalBytes := 0
	for {
		var runeLen int
		final := true
		switch {
		case t <= strCompactMax:
			runeLen = int(t)
			if runeLen == 0 {
				return "", nil
			}
			chunk, err := d.readRuneSlice(runeLen)
			if err != nil {
				return "", err
			}
			if buf == nil {
				return string(chunk), nil
			}
			return string(append(buf, chunk...)), nil
		case t >= strShortBase && t <= strShortMax:
			if err := d.need(1); err != nil {
				return "", err
			}
			runeLen = int(t-strShortBase)<<8 | int(d.data[d.pos])
			d.pos++
		case t == tagStringFinal:
			var err error
			runeLen, err = d.readUint16()
			if err != nil {
				return "", err
			}
		case t == tagStringChunk:
			final = false
			var err error
			runeLen, err = d.readUint16()
			if err != nil {
				return "", err
			}
		default:
			return "", ErrInvalidTag
		}
		if runeLen < 0 || runeLen > d.cfg.Limits.MaxCollection {
			return "", ErrBadLength
		}
		chunk, err := d.readRuneSlice(runeLen)
		if err != nil {
			return "", err
		}
		totalBytes += len(chunk)
		if totalBytes > d.cfg.Limits.MaxString {
			return "", ErrSizeLimit
		}
		buf = append(buf, chunk...)
		if final {
			if !utf8.Valid(buf) {
				return "", ErrInvalidUTF8
			}
			return string(buf), nil
		}
		t, err = d.readTag()
		if err != nil {
			return "", err
		}
	}
}

func (d *fastDecoder) readBinaryAfter(t byte) ([]byte, error) {
	var out []byte
	for {
		var byteLen int
		final := true
		switch {
		case t >= binCompactBase && t <= 0x2f:
			byteLen = int(t - binCompactBase)
			if err := d.need(byteLen); err != nil {
				return nil, err
			}
			chunk := d.data[d.pos : d.pos+byteLen]
			d.pos += byteLen
			if out == nil {
				cp := make([]byte, byteLen)
				copy(cp, chunk)
				return cp, nil
			}
			return append(out, chunk...), nil
		case t >= binShortBase && t <= binShortMax:
			if err := d.need(1); err != nil {
				return nil, err
			}
			byteLen = int(t-binShortBase)<<8 | int(d.data[d.pos])
			d.pos++
		case t == tagBinaryFinal:
			var err error
			byteLen, err = d.readUint16()
			if err != nil {
				return nil, err
			}
		case t == tagBinaryChunk:
			final = false
			var err error
			byteLen, err = d.readUint16()
			if err != nil {
				return nil, err
			}
		default:
			return nil, ErrInvalidTag
		}
		if byteLen < 0 || byteLen > d.cfg.Limits.MaxCollection {
			return nil, ErrBadLength
		}
		if len(out)+byteLen > d.cfg.Limits.MaxBinary {
			return nil, ErrSizeLimit
		}
		if err := d.need(byteLen); err != nil {
			return nil, err
		}
		out = append(out, d.data[d.pos:d.pos+byteLen]...)
		d.pos += byteLen
		if final {
			return out, nil
		}
		var err error
		t, err = d.readTag()
		if err != nil {
			return nil, err
		}
	}
}

func (d *fastDecoder) beginRef(v Value) (int, error) {
	if len(d.refs) >= d.cfg.Limits.MaxRefs {
		return -1, ErrSizeLimit
	}
	idx := len(d.refs)
	d.refs = append(d.refs, v)
	d.open = append(d.open, true)
	return idx, nil
}

func (d *fastDecoder) endRef(idx int) { d.open[idx] = false }

func (d *fastDecoder) resolveRef(idx int) (Value, error) {
	if idx < 0 || idx >= len(d.refs) {
		return Value{}, ErrRefOutOfRange
	}
	if d.open[idx] {
		if d.cfg.AllowCycles {
			return d.refs[idx], nil
		}
		return Value{}, ErrCircularGraph
	}
	return d.refs[idx], nil
}

func (d *fastDecoder) readClassDefBody() error {
	if len(d.classes) >= d.cfg.Limits.MaxClassDefs {
		return ErrSizeLimit
	}
	name, err := d.readString()
	if err != nil {
		return err
	}
	t, err := d.readTag()
	if err != nil {
		return err
	}
	count32, err := d.readIntAfter(t)
	if err != nil {
		return err
	}
	count := int(count32)
	if count < 0 || count > d.cfg.Limits.MaxCollection {
		return ErrBadLength
	}
	fields := make([]string, count)
	for i := 0; i < count; i++ {
		ft, err := d.readTag()
		if err != nil {
			return err
		}
		fn, err := d.readStringAfter(ft)
		if err != nil {
			return err
		}
		fields[i] = fn
	}
	d.classes = append(d.classes, classDef{name: name, fields: fields})
	return nil
}

func (d *fastDecoder) readString() (string, error) {
	t, err := d.readTag()
	if err != nil {
		return "", err
	}
	return d.readStringAfter(t)
}

func (d *fastDecoder) readValue() (Value, error) {
	d.depth++
	if d.depth > d.cfg.Limits.MaxDepth {
		d.depth--
		return Value{}, ErrDepthExceeded
	}
	t, err := d.readTag()
	if err != nil {
		d.depth--
		return Value{}, err
	}
	v, err := d.readValueAfter(t)
	d.depth--
	return v, err
}

func (d *fastDecoder) readValueAfter(t byte) (Value, error) {
	switch {
	case t <= strCompactMax:
		s, err := d.readStringAfter(t)
		return Value{kind: KindString, ptr: s}, err
	case t >= binCompactBase && t <= 0x2f,
		t >= binShortBase && t <= binShortMax,
		t == tagBinaryFinal, t == tagBinaryChunk:
		b, err := d.readBinaryAfter(t)
		return Value{kind: KindBinary, ptr: b}, err
	case t >= strShortBase && t <= strShortMax,
		t == tagStringFinal, t == tagStringChunk:
		s, err := d.readStringAfter(t)
		return Value{kind: KindString, ptr: s}, err
	case t >= long3Base && t <= long3Max,
		t >= long1Base && t <= long1Max,
		t >= long2Base && t <= long2Max,
		t == tagLongInt, t == tagLong:
		v, err := d.readLongAfter(t)
		return Value{kind: KindLong, i: v}, err
	case t >= int1Base && t <= int1Max,
		t >= int2Base && t <= int2Max,
		t >= int3Base && t <= int3Max,
		t == tagInt:
		v, err := d.readIntAfter(t)
		return Value{kind: KindInt, i: int64(v)}, err
	}

	switch t {
	case tagTrue:
		return Value{kind: KindBool, b: true}, nil
	case tagFalse:
		return Value{kind: KindBool, b: false}, nil
	case tagNull:
		return Value{kind: KindNull}, nil
	case tagDouble, tagDoubleByte, tagDoubleShort, tagDoubleFloat, 0x5b, 0x5c:
		f, err := d.readDoubleAfter(t)
		return Value{kind: KindDouble, f: f}, err
	case tagDateMillis, tagDateMinutes:
		return d.readDateAfter(t)
	case tagRef:
		rt, err := d.readTag()
		if err != nil {
			return Value{}, err
		}
		id, err := d.readIntAfter(rt)
		if err != nil {
			return Value{}, err
		}
		return d.resolveRef(int(id))
	case tagClassDef:
		if err := d.readClassDefBody(); err != nil {
			return Value{}, err
		}
		return d.readValue()
	case tagMapUntyped, tagMapTyped:
		return d.readMap(t)
	case tagObject:
		rt, err := d.readTag()
		if err != nil {
			return Value{}, err
		}
		id, err := d.readIntAfter(rt)
		if err != nil {
			return Value{}, err
		}
		return d.readObject(int(id))
	case tagListFix, tagListFixT, tagListVar, tagListVarU:
		return d.readListForm(t)
	default:
		if t >= objectDirectBase && t <= objectDirectMax {
			return d.readObject(int(t - objectDirectBase))
		}
		if t >= listFixTDirect && t <= listFixTDirectMax {
			return d.readFixedList(int(t - listFixTDirect))
		}
		if t >= listFixDirect && t <= listFixDirectMax {
			return d.readFixedList(int(t - listFixDirect))
		}
		return Value{}, ErrInvalidTag
	}
}

func (d *fastDecoder) readFixedList(n int) (Value, error) {
	if n < 0 || n > d.cfg.Limits.MaxCollection {
		return Value{}, ErrBadLength
	}
	if n == 0 {
		head := &valueID{}
		v := Value{kind: KindList, ptr: head}
		idx, err := d.beginRef(v)
		if err != nil {
			return Value{}, err
		}
		d.endRef(idx)
		return v, nil
	}

	// Peek the first element tag to decide whether the list is homogeneous
	// scalar without committing to a generic allocation.
	firstTag, ok := d.peekTag()
	if !ok {
		return Value{}, ErrTruncated
	}
	if kind, homogeneous := scalarListKind(firstTag); homogeneous {
		savePos := d.pos
		saveRefs := len(d.refs)
		saveOpen := len(d.open)
		sv, err := d.readScalarList(n, kind)
		if err == errMixedList {
			// Roll back the provisional ref slot and decode generically.
			d.pos = savePos
			d.refs = d.refs[:saveRefs]
			d.open = d.open[:saveOpen]
		} else if err != nil {
			return Value{}, err
		} else {
			return sv, nil
		}
	}

	head := &valueID{list: make([]Value, n)}
	v := Value{kind: KindList, ptr: head}
	idx, err := d.beginRef(v)
	if err != nil {
		return Value{}, err
	}
	for i := 0; i < n; i++ {
		child, err := d.readValue()
		if err != nil {
			return Value{}, err
		}
		head.list[i] = child
	}
	d.endRef(idx)
	return v, nil
}

var errMixedList = &mixedListError{}

type mixedListError struct{}

func (*mixedListError) Error() string { return "hessian: internal mixed-list rollback" }

func scalarListKind(t byte) (ValueKind, bool) {
	switch {
	case (t >= int1Base && t <= int3Max) || t == tagInt:
		return KindIntList, true
	case (t >= long3Base && t <= long3Max) || (t >= long1Base && t <= long2Max) ||
		t == tagLongInt || t == tagLong:
		return KindLongList, true
	case t == tagDouble || t == tagDoubleByte || t == tagDoubleShort ||
		t == tagDoubleFloat || t == 0x5b || t == 0x5c:
		return KindDoubleList, true
	case t == tagTrue || t == tagFalse:
		return KindBoolList, true
	case t <= strCompactMax || (t >= strShortBase && t <= strShortMax) ||
		t == tagStringFinal || t == tagStringChunk:
		return KindStringList, true
	default:
		return KindNull, false
	}
}

func tagMatchesListKind(t byte, kind ValueKind) bool {
	k, ok := scalarListKind(t)
	return ok && k == kind
}

func (d *fastDecoder) readScalarList(n int, kind ValueKind) (Value, error) {
	var v Value
	idx := -1
	switch kind {
	case KindIntList:
		arr, err := d.readIntArray(n)
		if err != nil {
			if err == errMixedList {
				return Value{}, errMixedList
			}
			return Value{}, err
		}
		v = Value{kind: kind, ptr: arr}
		idx, _ = d.beginRef(v)
	case KindLongList:
		arr, err := d.readLongArray(n)
		if err != nil {
			if err == errMixedList {
				return Value{}, errMixedList
			}
			return Value{}, err
		}
		v = Value{kind: kind, ptr: arr}
		idx, _ = d.beginRef(v)
	case KindDoubleList:
		arr := make([]float64, n)
		v = Value{kind: kind, ptr: arr}
		idx, _ = d.beginRef(v)
		for i := 0; i < n; i++ {
			t, err := d.readTag()
			if err != nil {
				return Value{}, err
			}
			if !tagMatchesListKind(t, KindDoubleList) {
				return Value{}, errMixedList
			}
			x, err := d.readDoubleAfter(t)
			if err != nil {
				return Value{}, err
			}
			arr[i] = x
		}
	case KindBoolList:
		arr := make([]bool, n)
		v = Value{kind: kind, ptr: arr}
		idx, _ = d.beginRef(v)
		for i := 0; i < n; i++ {
			t, err := d.readTag()
			if err != nil {
				return Value{}, err
			}
			if !tagMatchesListKind(t, KindBoolList) {
				return Value{}, errMixedList
			}
			arr[i] = t == tagTrue
		}
	case KindStringList:
		arr := make([]string, n)
		v = Value{kind: kind, ptr: arr}
		idx, _ = d.beginRef(v)
		for i := 0; i < n; i++ {
			t, err := d.readTag()
			if err != nil {
				return Value{}, err
			}
			if !tagMatchesListKind(t, KindStringList) {
				return Value{}, errMixedList
			}
			x, err := d.readStringAfter(t)
			if err != nil {
				return Value{}, err
			}
			arr[i] = x
		}
	}
	if idx >= 0 {
		d.endRef(idx)
	}
	return v, nil
}

func (d *fastDecoder) readListForm(t byte) (Value, error) {
	typed := t == tagListVar || t == tagListFixT
	if typed {
		if nt, ok := d.peekTag(); ok && isStringTag(nt) {
			if _, err := d.readString(); err != nil {
				return Value{}, err
			}
		}
	}
	fixed := t == tagListFix || t == tagListFixT
	if fixed {
		rt, err := d.readTag()
		if err != nil {
			return Value{}, err
		}
		n32, err := d.readIntAfter(rt)
		if err != nil {
			return Value{}, err
		}
		return d.readFixedList(int(n32))
	}

	head := &valueID{}
	v := Value{kind: KindList, ptr: head}
	idx, err := d.beginRef(v)
	if err != nil {
		return Value{}, err
	}
	if nt, ok := d.peekTag(); ok && isIntTag(nt) {
		rt, _ := d.readTag()
		n32, err := d.readIntAfter(rt)
		if err != nil {
			d.endRef(idx)
			return Value{}, err
		}
		n := int(n32)
		if n < 0 || n > d.cfg.Limits.MaxCollection {
			d.endRef(idx)
			return Value{}, ErrBadLength
		}
		if n > 0 {
			head.list = make([]Value, 0, n)
		}
	}
	for {
		nt, ok := d.peekTag()
		if !ok {
			d.endRef(idx)
			return Value{}, ErrTruncated
		}
		if nt == tagEnd {
			d.pos++
			break
		}
		if len(head.list) >= d.cfg.Limits.MaxCollection {
			d.endRef(idx)
			return Value{}, ErrSizeLimit
		}
		child, err := d.readValue()
		if err != nil {
			d.endRef(idx)
			return Value{}, err
		}
		head.list = append(head.list, child)
	}
	d.endRef(idx)
	return v, nil
}

func (d *fastDecoder) readMap(t byte) (Value, error) {
	if t == tagMapTyped {
		if nt, ok := d.peekTag(); ok && isStringTag(nt) {
			if _, err := d.readString(); err != nil {
				return Value{}, err
			}
		}
	}
	mv := &mapValue{}
	v := Value{kind: KindMap, ptr: &valueID{mp: mv}}
	idx, err := d.beginRef(v)
	if err != nil {
		return Value{}, err
	}
	count := 0
	for {
		nt, ok := d.peekTag()
		if !ok {
			d.endRef(idx)
			return Value{}, ErrTruncated
		}
		if nt == tagEnd {
			d.pos++
			break
		}
		if count >= d.cfg.Limits.MaxCollection {
			d.endRef(idx)
			return Value{}, ErrSizeLimit
		}
		k, err := d.readValue()
		if err != nil {
			d.endRef(idx)
			return Value{}, err
		}
		val, err := d.readValue()
		if err != nil {
			d.endRef(idx)
			return Value{}, err
		}
		mv.keys = append(mv.keys, k)
		mv.values = append(mv.values, val)
		count++
	}
	d.endRef(idx)
	return v, nil
}

func (d *fastDecoder) readObject(classID int) (Value, error) {
	if classID < 0 || classID >= len(d.classes) {
		return Value{}, ErrClassOutOfRange
	}
	def := d.classes[classID]
	n := len(def.fields)
	if n > d.cfg.Limits.MaxCollection {
		return Value{}, ErrSizeLimit
	}
	obj := &Object{Class: def.name, Fields: make(map[string]any, n)}
	v := Value{kind: KindObject, ptr: obj}
	idx, err := d.beginRef(v)
	if err != nil {
		return Value{}, err
	}
	for _, name := range def.fields {
		child, err := d.readValue()
		if err != nil {
			return Value{}, err
		}
		obj.Fields[name] = child.Interface()
	}
	d.endRef(idx)
	return v, nil
}

// readLongArray decodes n consecutive long values with a specialized hot
// loop. Compact one/two-octet longs (the common case for small identifiers)
// are parsed inline without the generic range-switch dispatch.
func (d *fastDecoder) readLongArray(n int) ([]int64, error) {
	arr := make([]int64, n)
	data := d.data
	pos := d.pos
	for i := 0; i < n; i++ {
		if pos >= len(data) {
			d.pos = pos
			return nil, ErrTruncated
		}
		t := data[pos]
		pos++
		switch {
		case t >= long1Base && t <= long1Max:
			arr[i] = int64(t) - 0xe0
		case t >= long2Base && t <= long2Max:
			if pos >= len(data) {
				d.pos = pos
				return nil, ErrTruncated
			}
			arr[i] = int64(int16(t-long2Base)<<8|int16(data[pos])) - 0x800
			pos++
		case t >= long3Base && t <= long3Max:
			if pos+1 >= len(data) {
				d.pos = pos
				return nil, ErrTruncated
			}
			arr[i] = int64(int32(t-long3Base)<<16|int32(data[pos])<<8|
				int32(data[pos+1])) - 0x40000
			pos += 2
		case t == tagLongInt:
			if pos+3 >= len(data) {
				d.pos = pos
				return nil, ErrTruncated
			}
			arr[i] = int64(int32(data[pos])<<24 | int32(data[pos+1])<<16 |
				int32(data[pos+2])<<8 | int32(data[pos+3]))
			pos += 4
		case t == tagLong:
			if pos+7 >= len(data) {
				d.pos = pos
				return nil, ErrTruncated
			}
			var x int64
			for j := 0; j < 8; j++ {
				x = x<<8 | int64(data[pos+j])
			}
			arr[i] = x
			pos += 8
		default:
			// First-element scalar assumption violated (mixed list).
			d.pos = pos
			return nil, errMixedList
		}
	}
	d.pos = pos
	return arr, nil
}

// readIntArray decodes n consecutive compact/full integers with a hot loop.
func (d *fastDecoder) readIntArray(n int) ([]int32, error) {
	arr := make([]int32, n)
	data := d.data
	pos := d.pos
	for i := 0; i < n; i++ {
		if pos >= len(data) {
			d.pos = pos
			return nil, ErrTruncated
		}
		t := data[pos]
		pos++
		switch {
		case t >= int1Base && t <= int1Max:
			arr[i] = int32(t) - 0x90
		case t >= int2Base && t <= int2Max:
			if pos >= len(data) {
				d.pos = pos
				return nil, ErrTruncated
			}
			arr[i] = int32(int16(t-int2Base)<<8|int16(data[pos])) - 0x800
			pos++
		case t >= int3Base && t <= int3Max:
			if pos+1 >= len(data) {
				d.pos = pos
				return nil, ErrTruncated
			}
			arr[i] = int32(t-int3Base)<<16 | int32(data[pos])<<8 |
				int32(data[pos+1]) - 0x40000
			pos += 2
		case t == tagInt:
			if pos+3 >= len(data) {
				d.pos = pos
				return nil, ErrTruncated
			}
			arr[i] = int32(data[pos])<<24 | int32(data[pos+1])<<16 |
				int32(data[pos+2])<<8 | int32(data[pos+3])
			pos += 4
		default:
			d.pos = pos
			return nil, errMixedList
		}
	}
	d.pos = pos
	return arr, nil
}
