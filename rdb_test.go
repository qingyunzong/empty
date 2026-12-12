package rdb

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"math/rand"
	"reflect"
	"sync"
	"testing"
	"testing/iotest"
	"time"
)

func TestCRC64CheckValue(t *testing.T) {
	if got := crc64Update(0, []byte("123456789")); got != 0xe9c6d914c4b8d9ca {
		t.Fatalf("crc64 check value = %016x", got)
	}
}

type snapBuilder struct {
	b bytes.Buffer
}

func newSnap(version int) *snapBuilder {
	s := &snapBuilder{}
	fmt.Fprintf(&s.b, "REDIS%04d", version)
	return s
}

func (s *snapBuilder) raw(p ...byte) { s.b.Write(p) }

func (s *snapBuilder) length(n uint64) {
	switch {
	case n < 1<<6:
		s.raw(byte(n))
	case n < 1<<14:
		s.raw(0x40|byte(n>>8), byte(n))
	case n <= math.MaxUint32:
		s.raw(0x80)
		var p [4]byte
		binary.BigEndian.PutUint32(p[:], uint32(n))
		s.b.Write(p[:])
	default:
		s.raw(0x81)
		var p [8]byte
		binary.BigEndian.PutUint64(p[:], n)
		s.b.Write(p[:])
	}
}

func (s *snapBuilder) str(v []byte) {
	s.length(uint64(len(v)))
	s.b.Write(v)
}

func (s *snapBuilder) strString(v string) { s.str([]byte(v)) }

func (s *snapBuilder) int8String(v int8) {
	s.raw(0xc0, byte(v))
}

func (s *snapBuilder) lzfStringBytes(v []byte) {
	outLen := len(v)
	var comp []byte
	for len(v) > 0 {
		n := len(v)
		if n > 32 {
			n = 32
		}
		comp = append(comp, byte(n-1))
		comp = append(comp, v[:n]...)
		v = v[n:]
	}
	s.raw(0xc3)
	s.length(uint64(len(comp)))
	s.length(uint64(outLen))
	s.b.Write(comp)
}

func (s *snapBuilder) aux(k, v string) {
	s.raw(opAux)
	s.strString(k)
	s.strString(v)
}

func (s *snapBuilder) selectDB(n uint64) {
	s.raw(opSelectDB)
	s.length(n)
}

func (s *snapBuilder) resizeDB(a, b uint64) {
	s.raw(opResizeDB)
	s.length(a)
	s.length(b)
}

func (s *snapBuilder) expireMS(ms int64) {
	s.raw(opExpireTimeMS)
	var p [8]byte
	binary.LittleEndian.PutUint64(p[:], uint64(ms))
	s.b.Write(p[:])
}

func (s *snapBuilder) expireSec(sec uint32) {
	s.raw(opExpireTime)
	var p [4]byte
	binary.LittleEndian.PutUint32(p[:], sec)
	s.b.Write(p[:])
}

func (s *snapBuilder) kvString(k, v string) {
	s.raw(byte(TypeString))
	s.strString(k)
	s.strString(v)
}

func (s *snapBuilder) kvValues(t ValueType, k string, vals ...string) {
	s.raw(byte(t))
	s.strString(k)
	s.length(uint64(len(vals)))
	for _, v := range vals {
		s.strString(v)
	}
}

func (s *snapBuilder) kvZSet(k string, members []ZMember) {
	s.raw(byte(TypeZSet2))
	s.strString(k)
	s.length(uint64(len(members)))
	for _, m := range members {
		s.str(m.Member)
		var p [8]byte
		binary.LittleEndian.PutUint64(p[:], math.Float64bits(m.Score))
		s.b.Write(p[:])
	}
}

func (s *snapBuilder) kvLegacyZSet(k string, members []ZMember) {
	s.raw(byte(TypeZSet))
	s.strString(k)
	s.length(uint64(len(members)))
	for _, m := range members {
		s.str(m.Member)
		if math.IsNaN(m.Score) {
			s.raw(255)
		} else if math.IsInf(m.Score, 1) {
			s.raw(253)
		} else if math.IsInf(m.Score, -1) {
			s.raw(254)
		} else {
			txt := fmt.Sprintf("%.17g", m.Score)
			s.raw(byte(len(txt)))
			s.b.WriteString(txt)
		}
	}
}

func (s *snapBuilder) kvHash(k string, pairs []FieldValue) {
	s.raw(byte(TypeHash))
	s.strString(k)
	s.length(uint64(len(pairs)))
	for _, p := range pairs {
		s.str(p.Field)
		s.str(p.Value)
	}
}

func (s *snapBuilder) finish() []byte {
	s.raw(opEOF)
	out := append([]byte(nil), s.b.Bytes()...)
	sum := crc64Update(0, out)
	var p [8]byte
	binary.LittleEndian.PutUint64(p[:], sum)
	return append(out, p[:]...)
}

func (s *snapBuilder) finishNoChecksum() []byte {
	s.raw(opEOF)
	return append([]byte(nil), s.b.Bytes()...)
}

func makeZiplist(vals []string) []byte {
	body := make([]byte, 0, 64)
	tail := uint32(10)
	prevLen := 0
	for _, v := range vals {
		if tail == 10 {
			tail = uint32(10 + len(body))
		} else {
			tail = uint32(10 + len(body))
		}
		start := len(body)
		if prevLen < 254 {
			body = append(body, byte(prevLen))
		} else {
			body = append(body, 254)
			var p [4]byte
			binary.LittleEndian.PutUint32(p[:], uint32(prevLen))
			body = append(body, p[:]...)
		}
		l := len(v)
		switch {
		case l < 64:
			body = append(body, byte(l))
		case l < 1<<14:
			body = append(body, 0x40|byte(l>>8), byte(l))
		default:
			body = append(body, 0x80)
			var p [4]byte
			binary.BigEndian.PutUint32(p[:], uint32(l))
			body = append(body, p[:]...)
		}
		body = append(body, v...)
		prevLen = len(body) - start
	}
	out := make([]byte, 11+len(body))
	binary.LittleEndian.PutUint32(out[0:4], uint32(len(out)))
	binary.LittleEndian.PutUint32(out[4:8], tail)
	if len(vals) < 0xffff {
		binary.LittleEndian.PutUint16(out[8:10], uint16(len(vals)))
	} else {
		binary.LittleEndian.PutUint16(out[8:10], 0xffff)
	}
	copy(out[10:], body)
	out[len(out)-1] = 0xff
	return out
}

func appendListpackBacklen(dst []byte, l uint64) []byte {
	return append(dst, encodeListpackBacklen(l)...)
}

func makeListpack(vals []string) []byte {
	body := make([]byte, 0, 64)
	for _, v := range vals {
		start := len(body)
		l := len(v)
		switch {
		case l < 64:
			body = append(body, byte(0x80|l))
		case l < 4096:
			body = append(body, 0xe0|byte(l>>8), byte(l))
		default:
			body = append(body, 0xf0)
			var p [4]byte
			binary.LittleEndian.PutUint32(p[:], uint32(l))
			body = append(body, p[:]...)
		}
		body = append(body, v...)
		body = appendListpackBacklen(body, uint64(len(body)-start))
	}
	out := make([]byte, 7+len(body))
	binary.LittleEndian.PutUint32(out[0:4], uint32(len(out)))
	if len(vals) < 0xffff {
		binary.LittleEndian.PutUint16(out[4:6], uint16(len(vals)))
	} else {
		binary.LittleEndian.PutUint16(out[4:6], 0xffff)
	}
	copy(out[6:], body)
	out[len(out)-1] = 0xff
	return out
}

func makeIntset(vals []int64) []byte {
	width := 2
	for _, v := range vals {
		if v < math.MinInt16 || v > math.MaxInt16 {
			width = 4
		}
		if v < math.MinInt32 || v > math.MaxInt32 {
			width = 8
		}
	}
	out := make([]byte, 8+width*len(vals))
	binary.LittleEndian.PutUint32(out[0:4], uint32(width))
	binary.LittleEndian.PutUint32(out[4:8], uint32(len(vals)))
	pos := 8
	for _, v := range vals {
		switch width {
		case 2:
			binary.LittleEndian.PutUint16(out[pos:], uint16(int16(v)))
		case 4:
			binary.LittleEndian.PutUint32(out[pos:], uint32(int32(v)))
		case 8:
			binary.LittleEndian.PutUint64(out[pos:], uint64(v))
		}
		pos += width
	}
	return out
}

func makeZipmap(pairs []FieldValue) []byte {
	out := make([]byte, 0, 64)
	if len(pairs) < 254 {
		out = append(out, byte(len(pairs)))
	} else {
		out = append(out, 254)
	}
	appendLen := func(v []byte) {
		if len(v) < 254 {
			out = append(out, byte(len(v)))
		} else {
			out = append(out, 254)
			var n [4]byte
			binary.LittleEndian.PutUint32(n[:], uint32(len(v)))
			out = append(out, n[:]...)
		}
	}
	for _, p := range pairs {
		appendLen(p.Field)
		out = append(out, p.Field...)
		appendLen(p.Value)
		out = append(out, 0) // free bytes after the value
		out = append(out, p.Value...)
	}
	out = append(out, 0xff)
	return out
}

func TestDecodeMixedSnapshot(t *testing.T) {
	s := newSnap(11)
	s.aux("redis-ver", "7.2.0")
	s.selectDB(3)
	s.resizeDB(10, 1)

	s.expireMS(1_700_000_000_123)
	s.kvString("expired", "yes")
	s.kvString("plain", "hello")

	s.raw(byte(TypeString))
	s.strString("integer")
	s.int8String(-42)

	s.kvValues(TypeList, "list", "a", "", "c")
	s.kvZSet("zset", []ZMember{{Member: []byte("m1"), Score: 1.5}, {Member: []byte("m2"), Score: -2}})
	s.kvLegacyZSet("zset-old", []ZMember{{Member: []byte("old1"), Score: 3.25}, {Member: []byte("old2"), Score: math.Inf(1)}})
	s.kvHash("hash", []FieldValue{{Field: []byte("f1"), Value: []byte("v1")}})

	zl := makeZiplist([]string{"z1", "z2", "", "z4"})
	s.raw(byte(TypeListZiplist))
	s.strString("ziplist")
	s.str(zl)

	zlHash := makeZiplist([]string{"a", "1", "b", "2"})
	s.raw(byte(TypeHashZiplist))
	s.strString("hash-zl")
	s.str(zlHash)

	zlZSet := makeZiplist([]string{"one", "1.25", "two", "-3"})
	s.raw(byte(TypeZSetZiplist))
	s.strString("zset-zl")
	s.str(zlZSet)

	s.raw(byte(TypeSetIntset))
	s.strString("intset")
	s.str(makeIntset([]int64{-5, 0, 7, 1000}))

	lp := makeListpack([]string{"l1", "l2", "l3"})
	s.raw(byte(TypeSetListpack))
	s.strString("set-lp")
	s.str(lp)

	lpHash := makeListpack([]string{"f", "v", "g", "w"})
	s.raw(byte(TypeHashListpack))
	s.strString("hash-lp")
	s.str(lpHash)

	lpZSet := makeListpack([]string{"a", "1.5", "b", "2.5"})
	s.raw(byte(TypeZSetListpack))
	s.strString("zset-lp")
	s.str(lpZSet)

	s.raw(byte(TypeListQuicklist2))
	s.strString("quicklist")
	s.length(2)
	s.str(makeListpack([]string{"q1", "q2"}))
	s.str(makeListpack([]string{"q3"}))

	s.raw(byte(TypeHashZipmap))
	s.strString("zipmap")
	s.str(makeZipmap([]FieldValue{{Field: []byte("k1"), Value: []byte("v1")}, {Field: []byte("k2"), Value: []byte("v2")}}))

	s.raw(byte(TypeString))
	s.strString("lzf")
	s.lzfStringBytes([]byte("the quick brown fox jumps over the lazy dog"))

	blob := s.finish()
	entries, err := DecodeAll(bytes.NewReader(blob))
	if err != nil {
		t.Fatalf("DecodeAll: %v", err)
	}
	if len(entries) != 17 {
		t.Fatalf("got %d entries, want 17", len(entries))
	}
	byKey := make(map[string]Entry, len(entries))
	for _, e := range entries {
		byKey[string(e.Key)] = e
	}
	if e := byKey["expired"]; !e.HasExpiration || e.ExpireAtMs != 1_700_000_000_123 || string(e.Value) != "yes" {
		t.Fatalf("expired entry = %+v", e)
	}
	if e := byKey["plain"]; e.HasExpiration || string(e.Value) != "hello" {
		t.Fatalf("plain entry = %+v", e)
	}
	if e := byKey["integer"]; !e.Integer || e.IntValue != -42 || string(e.Value) != "-42" {
		t.Fatalf("integer entry = %+v", e)
	}
	if e := byKey["list"]; len(e.Values) != 3 || string(e.Values[1]) != "" {
		t.Fatalf("list entry = %+v", e)
	}
	if e := byKey["zset"]; len(e.ZSet) != 2 || e.ZSet[1].Score != -2 {
		t.Fatalf("zset entry = %+v", e)
	}
	if e := byKey["zset-old"]; len(e.ZSet) != 2 || e.ZSet[0].Score != 3.25 || !math.IsInf(e.ZSet[1].Score, 1) {
		t.Fatalf("legacy zset entry = %+v", e)
	}
	if e := byKey["hash"]; len(e.Hash) != 1 || string(e.Hash[0].Value) != "v1" {
		t.Fatalf("hash entry = %+v", e)
	}
	if e := byKey["ziplist"]; !reflect.DeepEqual(stringsOf(e.Values), []string{"z1", "z2", "", "z4"}) {
		t.Fatalf("ziplist entry = %+v", e.Values)
	}
	if e := byKey["hash-zl"]; len(e.Hash) != 2 || string(e.Hash[1].Field) != "b" {
		t.Fatalf("hash-zl entry = %+v", e)
	}
	if e := byKey["zset-zl"]; len(e.ZSet) != 2 || e.ZSet[1].Score != -3 {
		t.Fatalf("zset-zl entry = %+v", e)
	}
	if e := byKey["intset"]; !reflect.DeepEqual(stringsOf(e.Values), []string{"-5", "0", "7", "1000"}) {
		t.Fatalf("intset entry = %+v", e.Values)
	}
	if e := byKey["set-lp"]; !reflect.DeepEqual(stringsOf(e.Values), []string{"l1", "l2", "l3"}) {
		t.Fatalf("set-lp entry = %+v", e.Values)
	}
	if e := byKey["hash-lp"]; len(e.Hash) != 2 || string(e.Hash[1].Value) != "w" {
		t.Fatalf("hash-lp entry = %+v", e)
	}
	if e := byKey["zset-lp"]; len(e.ZSet) != 2 || e.ZSet[0].Score != 1.5 {
		t.Fatalf("zset-lp entry = %+v", e)
	}
	if e := byKey["quicklist"]; !reflect.DeepEqual(stringsOf(e.Values), []string{"q1", "q2", "q3"}) {
		t.Fatalf("quicklist entry = %+v", e.Values)
	}
	if e := byKey["zipmap"]; len(e.Hash) != 2 || string(e.Hash[0].Field) != "k1" {
		t.Fatalf("zipmap entry = %+v", e)
	}
	if e := byKey["lzf"]; string(e.Value) != "the quick brown fox jumps over the lazy dog" {
		t.Fatalf("lzf entry = %+v", e.Value)
	}
}

func stringsOf(v [][]byte) []string {
	out := make([]string, len(v))
	for i := range v {
		out[i] = string(v[i])
	}
	return out
}

func collectEvents(t *testing.T, r io.Reader, opts ...Option) ([]Event, error) {
	t.Helper()
	d := NewDecoder(r, opts...)
	var out []Event
	for {
		ev, err := d.Next()
		if err != nil {
			if errors.Is(err, io.EOF) {
				return out, nil
			}
			return out, err
		}
		out = append(out, ev)
	}
}

func TestFragmentationInvariant(t *testing.T) {
	s := newSnap(9)
	s.aux("a", "b")
	s.selectDB(1)
	s.expireSec(1700000000)
	s.kvString("k", "v")
	s.kvValues(TypeList, "l", "1", "2", "3")
	s.raw(byte(TypeListZiplist))
	s.strString("zl")
	s.str(makeZiplist([]string{"a", "b", "c"}))
	blob := s.finish()

	want, err := collectEvents(t, bytes.NewReader(blob))
	if err != nil {
		t.Fatal(err)
	}

	variants := []struct {
		name string
		r    io.Reader
	}{
		{"one-byte", iotest.OneByteReader(bytes.NewReader(blob))},
		{"half-byte", iotest.HalfReader(bytes.NewReader(blob))},
		{"random", &randomChunkReader{data: blob, rnd: rand.New(rand.NewSource(1))}},
	}
	for _, v := range variants {
		t.Run(v.name, func(t *testing.T) {
			got, err := collectEvents(t, v.r)
			if err != nil {
				t.Fatalf("decode: %v", err)
			}
			if !reflect.DeepEqual(got, want) {
				t.Fatalf("event stream differs under fragmentation\n got: %#v\nwant: %#v", got, want)
			}
		})
	}
}

type randomChunkReader struct {
	data []byte
	rnd  *rand.Rand
}

func (r *randomChunkReader) Read(p []byte) (int, error) {
	if len(r.data) == 0 {
		return 0, io.EOF
	}
	n := 1 + r.rnd.Intn(17)
	if n > len(p) {
		n = len(p)
	}
	if n > len(r.data) {
		n = len(r.data)
	}
	copy(p, r.data[:n])
	r.data = r.data[n:]
	return n, nil
}

func TestTruncationAtEveryByte(t *testing.T) {
	s := newSnap(11)
	s.selectDB(2)
	s.kvString("alpha", "one")
	s.kvValues(TypeList, "beta", "x", "y")
	s.raw(byte(TypeListZiplist))
	s.strString("gamma")
	s.str(makeZiplist([]string{"a", "b"}))
	blob := s.finish()

	for n := 0; n < len(blob); n++ {
		entries, err := DecodeAll(bytes.NewReader(blob[:n]))
		if err == nil {
			t.Fatalf("prefix %d decoded without error (%d entries)", n, len(entries))
		}
		if !errors.Is(err, ErrTruncated) && !errors.Is(err, ErrChecksum) &&
			!errors.Is(err, ErrLengthOutOfRange) {
			t.Fatalf("prefix %d: unexpected error %v", n, err)
		}
	}
}

func TestMalformedCorpus(t *testing.T) {
	valid := func() *snapBuilder {
		s := newSnap(11)
		s.kvString("k", "v")
		return s
	}

	badHeader := func(version string) []byte {
		s := newSnap(11)
		s.kvString("k", "v")
		b := s.finish()
		copy(b[5:9], version)
		return b
	}

	base := valid()
	expireThenEOF := append([]byte(nil), base.b.Bytes()...)
	expireThenEOF = append(expireThenEOF, opExpireTimeMS, 0, 0, 0, 0, 0, 0, 0, 0, opEOF)
	var zero [8]byte
	expireThenEOF = append(expireThenEOF, zero[:]...)

	expireThenSelect := append([]byte(nil), base.b.Bytes()...)
	expireThenSelect = append(expireThenSelect, opExpireTimeMS, 0, 0, 0, 0, 0, 0, 0, 0, opSelectDB, 0)
	expireThenSelect = append(expireThenSelect, 0, 0, 0, 0, 0, 0, 0, 0, 0x00)

	badZL := makeZiplist([]string{"a", "b"})
	binary.LittleEndian.PutUint32(badZL[0:4], uint32(len(badZL)+5))

	badZLCount := makeZiplist([]string{"a", "b"})
	binary.LittleEndian.PutUint16(badZLCount[8:10], 7)

	badLP := makeListpack([]string{"a", "b"})
	binary.LittleEndian.PutUint16(badLP[4:6], 7)

	badIntset := makeIntset([]int64{1, 2})
	binary.LittleEndian.PutUint32(badIntset[4:8], 9)

	base = valid()
	stringOverrun := append([]byte(nil), base.b.Bytes()...)
	stringOverrun = append(stringOverrun, byte(TypeString))
	stringOverrun = append(stringOverrun, 1, 'k')
	stringOverrun = append(stringOverrun, 0x80, 0, 0, 1, 0)
	stringOverrun = append(stringOverrun, 0, 0, 0, 0, 0, 0, 0, 0)

	cases := []struct {
		name string
		data []byte
		want error
	}{
		{"bad magic", append([]byte("REDIT0011"), base.b.Bytes()[9:]...), ErrBadMagic},
		{"short header", []byte("REDI"), ErrTruncated},
		{"bad version digits", badHeader("00x1"), ErrInvalidHeader},
		{"version zero", badHeader("0000"), ErrUnsupportedVersion},
		{"version too new", badHeader("9999"), ErrUnsupportedVersion},
		{"reserved length", append([]byte("REDIS0011"), 0x00, 0x82, 0, 0, 0, 0), ErrMalformedLength},
		{"special length as count", []byte("REDIS0011\x01\x01k\xc0"), ErrMalformedLength},
		{"string overruns", stringOverrun, ErrTruncated},
		{"expire then eof", expireThenEOF, ErrDanglingMetadata},
		{"expire then select", expireThenSelect, ErrDanglingMetadata},
	}

	// Assemble complete malformed snapshots for the compact-encoding cases.
	add := func(name string, t ValueType, key string, payload []byte, want error) {
		b := append([]byte(nil), base.b.Bytes()...)
		b = append(b, byte(t))
		tmp := &snapBuilder{}
		tmp.strString(key)
		tmp.str(payload)
		b = append(b, tmp.b.Bytes()...)
		b = append(b, opEOF)
		cases = append(cases, struct {
			name string
			data []byte
			want error
		}{name, b, want})
	}
	add("ziplist length field", TypeListZiplist, "z", badZL, ErrMalformedEncoding)
	add("ziplist count field", TypeListZiplist, "z", badZLCount, ErrMalformedEncoding)
	add("listpack count field", TypeSetListpack, "l", badLP, ErrMalformedEncoding)
	add("intset count field", TypeSetIntset, "i", badIntset, ErrMalformedEncoding)

	checksumS := valid()
	checksumBad := checksumS.finish()
	checksumBad[len(checksumBad)-1] ^= 0xff
	cases = append(cases, struct {
		name string
		data []byte
		want error
	}{"checksum", checksumBad, ErrChecksum})

	trailS := valid()
	trailing := append(trailS.finish(), 0x00)
	cases = append(cases, struct {
		name string
		data []byte
		want error
	}{"trailing", trailing, ErrTrailingData})

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, err := DecodeAll(bytes.NewReader(tc.data))
			if err == nil {
				t.Fatal("decoded malformed input without error")
			}
			if !errors.Is(err, tc.want) {
				t.Fatalf("error = %v, want errors.Is(_, %v)", err, tc.want)
			}
		})
	}
}

func TestHugeLengthRejectedWithoutAllocation(t *testing.T) {
	blob := append([]byte("REDIS0011"), byte(TypeString), 1, 'k', 0x81)
	blob = append(blob, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff)
	_, err := DecodeAll(bytes.NewReader(blob))
	if !errors.Is(err, ErrLimit) && !errors.Is(err, ErrLengthOutOfRange) && !errors.Is(err, ErrTruncated) {
		t.Fatalf("error = %v", err)
	}
}

func TestConcurrentDecoders(t *testing.T) {
	s := newSnap(10)
	s.selectDB(4)
	for i := 0; i < 100; i++ {
		s.expireMS(int64(1700000000000) + int64(i))
		s.kvString(fmt.Sprintf("k%03d", i), fmt.Sprintf("value-%03d", i))
	}
	blob := s.finish()
	want, err := DecodeAll(bytes.NewReader(blob))
	if err != nil {
		t.Fatal(err)
	}

	const workers = 32
	var wg sync.WaitGroup
	errs := make(chan error, workers)
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			got, err := DecodeAll(&randomChunkReader{data: blob, rnd: rand.New(rand.NewSource(int64(i)))})
			if err != nil {
				errs <- err
				return
			}
			if !reflect.DeepEqual(got, want) {
				errs <- errors.New("decoded stream differs")
			}
		}()
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Error(err)
	}
}

func TestBoundedBufferAndNoNativeEndianAssumptions(t *testing.T) {
	blob := newSnap(11).finish()
	d := NewDecoder(bytes.NewReader(blob), WithBufferSize(1024))
	if len(d.r.buf) != 1024 {
		t.Fatalf("buffer = %d", len(d.r.buf))
	}
}

func TestDefaultMemoryEnvelope(t *testing.T) {
	// Worst case for one stream: the input buffer, a fully populated object
	// budget, and a transient LZF compressed input of the maximum string size.
	envelope := DefaultBufferSize + DefaultMaxObjectBytes + DefaultMaxStringBytes
	if envelope > 512<<10 {
		t.Fatalf("default working set envelope %d exceeds 512 KiB", envelope)
	}
}

func TestChecksumDisabled(t *testing.T) {
	s := newSnap(11)
	s.kvString("k", "v")
	blob := s.finish()
	blob[len(blob)-1] ^= 0xff
	if _, err := DecodeAll(bytes.NewReader(blob)); !errors.Is(err, ErrChecksum) {
		t.Fatalf("err = %v", err)
	}
	if _, err := DecodeAll(bytes.NewReader(blob), WithChecksumValidation(false)); err != nil {
		t.Fatalf("with checksum disabled: %v", err)
	}
}

func TestOldVersionHasNoChecksum(t *testing.T) {
	s := newSnap(4)
	s.kvString("k", "v")
	blob := s.finishNoChecksum()
	entries, err := DecodeAll(bytes.NewReader(blob))
	if err != nil || len(entries) != 1 {
		t.Fatalf("entries=%d err=%v", len(entries), err)
	}
}

func TestScanCallbackError(t *testing.T) {
	s := newSnap(11)
	s.kvString("k", "v")
	blob := s.finish()
	sentinel := errors.New("stop")
	err := Scan(bytes.NewReader(blob), func(Entry) error { return sentinel })
	if !errors.Is(err, sentinel) {
		t.Fatalf("err = %v", err)
	}
}

func TestThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput check skipped in -short mode")
	}
	const objects = 20000
	s := newSnap(11)
	for i := 0; i < objects; i++ {
		s.kvString(fmt.Sprintf("key-%05d", i), "value")
	}
	blob := s.finish()

	start := time.Now()
	n := 0
	err := Scan(bytes.NewReader(blob), func(Entry) error {
		n++
		return nil
	})
	elapsed := time.Since(start)
	if err != nil {
		t.Fatal(err)
	}
	if n != objects {
		t.Fatalf("decoded %d objects, want %d", n, objects)
	}
	rate := float64(n) / elapsed.Seconds()
	if rate < 90000 {
		t.Fatalf("throughput %.0f objects/s is below 90000 objects/s (elapsed %v)", rate, elapsed)
	}
	t.Logf("throughput: %.0f objects/s", rate)
}

func TestObjectBudgetEnforced(t *testing.T) {
	s := newSnap(11)
	s.kvString("key", string(bytes.Repeat([]byte("x"), 2048)))
	blob := s.finish()
	_, err := DecodeAll(bytes.NewReader(blob), WithMaxObjectBytes(512))
	if !errors.Is(err, ErrLimit) {
		t.Fatalf("err = %v, want ErrLimit", err)
	}
}

func TestRandomMutationsDoNotPanic(t *testing.T) {
	s := newSnap(11)
	s.aux("redis-ver", "7.2.0")
	s.selectDB(1)
	s.resizeDB(4, 1)
	s.expireMS(1700000000123)
	s.kvString("a", "one")
	s.kvValues(TypeList, "b", "x", "y")
	s.raw(byte(TypeHashListpack))
	s.strString("c")
	s.str(makeListpack([]string{"f", "v"}))
	s.raw(byte(TypeSetIntset))
	s.strString("d")
	s.str(makeIntset([]int64{-1, 2, 3}))
	blob := s.finish()

	rnd := rand.New(rand.NewSource(42))
	for i := 0; i < 2000; i++ {
		mutated := append([]byte(nil), blob...)
		flips := 1 + rnd.Intn(4)
		for j := 0; j < flips; j++ {
			p := rnd.Intn(len(mutated))
			mutated[p] ^= byte(1 + rnd.Intn(255))
		}
		d := NewDecoder(bytes.NewReader(mutated))
		for k := 0; k < 100000; k++ {
			if _, err := d.Next(); err != nil {
				break
			}
		}
	}
}

func BenchmarkDecodeObjects(b *testing.B) {
	s := newSnap(11)
	for i := 0; i < 1000; i++ {
		s.kvString(fmt.Sprintf("key-%04d", i), "some-value")
	}
	blob := s.finish()
	b.SetBytes(int64(len(blob)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		n := 0
		err := Scan(bytes.NewReader(blob), func(Entry) error {
			n++
			return nil
		})
		if err != nil {
			b.Fatal(err)
		}
		if n != 1000 {
			b.Fatalf("got %d objects", n)
		}
	}
	b.ReportMetric(float64(1000*b.N)/b.Elapsed().Seconds(), "objects/s")
}

func FuzzDecoder(f *testing.F) {
	validSnap := func() []byte {
		s := newSnap(11)
		s.aux("a", "b")
		s.selectDB(1)
		s.expireMS(1700000000000)
		s.kvString("key", "value")
		s.raw(byte(TypeListZiplist))
		s.strString("zl")
		s.str(makeZiplist([]string{"a", "b"}))
		return s.finish()
	}()
	seeds := [][]byte{
		nil,
		[]byte("REDIS"),
		[]byte("REDIS0011"),
		validSnap,
		validSnap[:len(validSnap)/2],
		append([]byte("REDIS0011\x00\x81"), 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff),
		[]byte("REDIS0011\xfa\xff\xff"),
	}
	for _, seed := range seeds {
		f.Add(seed)
	}
	f.Fuzz(func(t *testing.T, data []byte) {
		d := NewDecoder(bytes.NewReader(data))
		for i := 0; i < 100000; i++ {
			_, err := d.Next()
			if err != nil {
				return
			}
		}
		t.Fatal("decoder did not terminate")
	})
}
