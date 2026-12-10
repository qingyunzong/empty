package sbe_test

import (
	"bytes"
	"errors"
	"testing"

	"prescreen.local/ps-877bc5ccb7/sbe"
)

func TestWidth8DimensionAndVariablePrefix(t *testing.T) {
	schema := sbe.NewSchema(3, 1)
	group := sbe.NewGroup("Small", 1, sbe.Width8,
		[]sbe.Field{sbe.FieldDef("X", 1, sbe.U8())},
		nil,
		[]sbe.VarData{sbe.VarDataDef("Tag", 2, sbe.Width8)},
	)
	template := sbe.NewTemplate(1, "SmallMessage", nil, []*sbe.Group{group}, nil)
	if err := schema.Add(template); err != nil {
		t.Fatal(err)
	}

	node := sbe.NewNode()
	node.Groups["Small"] = []*sbe.Node{
		{Values: map[string]sbe.NodeValue{"X": sbe.NodeU(7)}, Data: map[string][]byte{"Tag": []byte("a")}},
		{Values: map[string]sbe.NodeValue{"X": sbe.NodeU(9)}, Data: map[string][]byte{"Tag": []byte("bb")}},
	}
	frame, err := sbe.AppendNode(nil, schema, 1, node)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := sbe.VerifyExact(frame, schema); err != nil {
		t.Fatal(err)
	}
	decoded, err := sbe.DecodeNode(frame, schema)
	if err != nil {
		t.Fatal(err)
	}
	entries := decoded.Groups["Small"]
	if len(entries) != 2 || entries[0].Values["X"].U != 7 ||
		string(entries[0].Data["Tag"]) != "a" || entries[1].Values["X"].U != 9 ||
		string(entries[1].Data["Tag"]) != "bb" {
		t.Fatalf("width8 decode mismatch: %+v", entries)
	}
	reencoded, err := sbe.AppendNode(nil, schema, 1, decoded)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(reencoded, frame) {
		t.Fatal("width8 re-encode mismatch")
	}

	bad := append([]byte(nil), frame...)
	bad[sbe.HeaderSize+group.HeaderOffset+2] = 255
	if _, err := sbe.VerifyFrame(bad, schema); !errors.Is(err, sbe.ErrDimension) {
		t.Fatalf("width8 huge count error=%v want ErrDimension", err)
	}
}
