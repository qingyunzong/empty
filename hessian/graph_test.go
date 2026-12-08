package hessian

import (
	"reflect"
	"strings"
	"testing"
)

type person struct {
	Name string `hessian:"name"`
	Age  int32  `hessian:"age"`
}

type address struct {
	City   string   `hessian:"city"`
	Owner  *person  `hessian:"owner"`
	Labels []string `hessian:"labels"`
}

func TestCollections(t *testing.T) {
	list := []any{int64(1), "two", true, nil, 3.5, []byte{4, 5}}
	got := roundTrip(t, list).([]any)
	if len(got) != len(list) {
		t.Fatalf("list len: %d", len(got))
	}
	if num(got[0]) != 1 || got[1] != "two" || got[2] != true || got[3] != nil || got[4] != 3.5 {
		t.Fatalf("list contents: %#v", got)
	}
	if !bytesEqual(got[5].([]byte), []byte{4, 5}) {
		t.Fatalf("nested binary: %v", got[5])
	}

	m := map[string]any{"k1": int64(10), "k2": "v2", "nested": map[int64]bool{3: true}}
	gotM := roundTrip(t, m).(map[any]any)
	if num(gotM["k1"]) != 10 || gotM["k2"] != "v2" {
		t.Fatalf("map: %#v", gotM)
	}
	nested := gotM["nested"].(map[any]any)
	if nested[int64(3)] != true {
		t.Fatalf("nested map: %#v", nested)
	}

	nestedList := make([]any, 200)
	for i := range nestedList {
		nestedList[i] = int64(i)
	}
	gotL := roundTrip(t, nestedList).([]any)
	if len(gotL) != 200 || num(gotL[199]) != 199 {
		t.Fatalf("long list failure")
	}
}

func TestStructRoundTrip(t *testing.T) {
	p := &person{Name: "ada", Age: 36}
	data, err := Marshal(p)
	if err != nil {
		t.Fatal(err)
	}
	var cfg Config
	cfg.RegisterType("prescreen.local/ps-a0519c5226/hessian.person", reflect.TypeOf(person{}))
	out, err := NewDecoderWithConfig(data, cfg).Decode()
	if err != nil {
		t.Fatal(err)
	}
	p2, ok := out.(*person)
	if !ok {
		t.Fatalf("type: %T", out)
	}
	if *p2 != *p {
		t.Fatalf("struct: %#v", p2)
	}
}

func TestGenericObject(t *testing.T) {
	a := &address{City: "sh", Owner: &person{Name: "g", Age: 1}, Labels: []string{"x"}}
	data, err := Marshal(a)
	if err != nil {
		t.Fatal(err)
	}
	out, err := Unmarshal(data)
	if err != nil {
		t.Fatal(err)
	}
	obj, ok := out.(*Object)
	if !ok {
		t.Fatalf("want *Object, got %T", out)
	}
	if obj.Class != "prescreen.local/ps-a0519c5226/hessian.address" {
		t.Fatalf("class: %s", obj.Class)
	}
	if obj.Fields["city"] != "sh" {
		t.Fatalf("city: %v", obj.Fields["city"])
	}
	owner, ok := obj.Fields["owner"].(*Object)
	if !ok || owner.Fields["name"] != "g" {
		t.Fatalf("owner: %#v", obj.Fields["owner"])
	}
}

func TestSharedReferenceDAG(t *testing.T) {
	shared := &person{Name: "shared", Age: 9}
	root := &address{City: "c", Owner: shared, Labels: []string{"a"}}
	// Build a slice referencing the same pointer twice.
	graph := []any{shared, shared, root}
	data, err := Marshal(graph)
	if err != nil {
		t.Fatal(err)
	}
	out, err := Unmarshal(data)
	if err != nil {
		t.Fatal(err)
	}
	sl := out.([]any)
	o1 := sl[0].(*Object)
	o2 := sl[1].(*Object)
	if !reflect.DeepEqual(o1, o2) {
		t.Fatal("shared refs did not dedupe")
	}
	// Identity must be preserved, not just equality.
	if !samePointer(o1, o2) {
		t.Fatal("reference identity lost")
	}
}

func TestCycleRejected(t *testing.T) {
	// Self-referential slice: s[0] == s.
	s := make([]any, 1)
	s[0] = s
	if _, err := Marshal(s); err != ErrCircularGraph {
		t.Fatalf("encoder cycle: %v", err)
	}

	m := map[string]any{}
	m["self"] = m
	if _, err := Marshal(m); err != ErrCircularGraph {
		t.Fatalf("encoder map cycle: %v", err)
	}
}

func samePointer(a, b any) bool {
	return reflect.ValueOf(a).Pointer() == reflect.ValueOf(b).Pointer()
}

func bytesEqual(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

func TestMalformedNoPanic(t *testing.T) {
	cases := map[string][]byte{
		"empty":          {},
		"truncated int":  {tagInt, 0, 0},
		"truncated long": {tagLong, 1, 2, 3},
		"truncated date": {tagDateMinutes, 0, 0},
		"reserved 0x40":  {0x40},
		"reserved 0x45":  {0x45},
		"reserved 0x50":  {0x50},
		"bad tag":        {0x47},
		"string trunc":   {0x05, 'a'},
		"binary trunc":   {0x24, 1, 2},
		"ref oob":        {tagRef, 0x90},
		"class oob":      {objectDirectBase},
		"class oob O":    {tagObject, 0x90},
		"map no end":     {tagMapUntyped, 0x00},
		"list no end":    {tagListVarU},
		"bad int len":    {tagListFix, tagInt, 0xff, 0xff, 0xff, 0xff},
		"chunk trunc":    {tagStringChunk, 0x00, 0x05, 'a'},
		"binary chunk":   {tagBinaryChunk, 0x00, 0x05, 1},
		"double trunc":   {tagDouble, 0, 0, 0},
		"classdef bad":   {tagClassDef, 0x00, tagInt, 0xff, 0xff, 0xff, 0xff},
		"var list neg":   {tagListVar, tagInt, 0x8f},
	}
	for name, p := range cases {
		t.Run(name, func(t *testing.T) {
			var err error
			func() {
				defer func() {
					if r := recover(); r != nil {
						t.Fatalf("panic: %v", r)
					}
				}()
				_, err = Unmarshal(p)
			}()
			if err == nil {
				t.Fatalf("expected error for %s", name)
			}
		})
	}
}

func TestTrailingData(t *testing.T) {
	data, _ := Marshal(int64(1))
	data = append(data, tagNull)
	if _, err := Unmarshal(data); err != ErrTrailingData {
		t.Fatalf("trailing: %v", err)
	}
	cfg := Config{AllowTrailing: true}
	if _, err := NewDecoderWithConfig(data, cfg).Decode(); err != nil {
		t.Fatalf("allow trailing: %v", err)
	}
}

func TestLimits(t *testing.T) {
	// Reference beyond slot count.
	payload := []byte{tagRef, tagInt, 0x00, 0x01, 0x00, 0x00}
	if _, err := Unmarshal(payload); err != ErrRefOutOfRange {
		t.Fatalf("ref oob: %v", err)
	}

	// Depth limit via nested fixed lists.
	cfg := Config{Limits: Limits{MaxDepth: 10}}
	var buf []byte
	for i := 0; i < 20; i++ {
		buf = append(buf, listFixDirect+1)
	}
	buf = append(buf, tagNull)
	if _, err := NewDecoderWithConfig(buf, cfg).Decode(); err != ErrDepthExceeded {
		t.Fatalf("depth: %v", err)
	}
}

func TestStreamAPI(t *testing.T) {
	data, err := Marshal("stream-value")
	if err != nil {
		t.Fatal(err)
	}
	dec, err := NewStreamDecoder(strings.NewReader(string(data)), Config{})
	if err != nil {
		t.Fatal(err)
	}
	v, err := dec.Decode()
	if err != nil || v != "stream-value" {
		t.Fatalf("stream: %v %v", v, err)
	}
}
