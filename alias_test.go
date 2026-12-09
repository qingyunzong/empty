package chblock_test

import (
	"bytes"
	"testing"

	root "prescreen.local/ps-ae45395211"
	chblock "prescreen.local/ps-ae45395211/chblock"
)

func TestRootImportAliasRoundTrip(t *testing.T) {
	block := &root.Block{
		Format: root.FormatNative,
		Rows:   1,
		Columns: []root.Column{{
			Name: "value",
			Type: "UInt8",
			Values: []root.Value{{
				Kind: root.ValueUInt,
				U:    7,
			}},
		}},
	}
	data, err := root.EncodeNative(block)
	if err != nil {
		t.Fatalf("root EncodeNative: %v", err)
	}
	decoded, err := root.DecodeNative(bytes.NewReader(data), root.WithMaxRows(1))
	if err != nil {
		t.Fatalf("root DecodeNative: %v", err)
	}
	if decoded.Columns[0].Values[0].U != 7 {
		t.Fatalf("decoded value=%d want 7", decoded.Columns[0].Values[0].U)
	}

	var code chblock.Code = root.CodeBudget
	if !root.IsCode(&root.ProtocolError{Code: code}, root.CodeBudget) {
		t.Fatal("root and canonical Code aliases are not interchangeable")
	}
}
