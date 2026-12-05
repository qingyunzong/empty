package rfc5444_test

import (
	"testing"

	root "prescreen.local/ps-bab6ad174c"
	core "prescreen.local/ps-bab6ad174c/rfc5444"
)

func TestRootImportAliasSmoke(t *testing.T) {
	if root.Version0 != core.Version0 || root.IPv6AddressLength != 16 {
		t.Fatal("root constants do not match core package")
	}

	packet := &root.Packet{
		Messages: []*root.Message{{
			Type:          1,
			AddressLength: root.IPv4AddressLength,
			AddressBlocks: []*root.AddressBlock{{
				Objects: []root.AddressObject{
					root.NewFullAddressObject([]byte{10, 0, 0, 1}),
				},
			}},
		}},
	}
	encoded, err := packet.Encode()
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := root.ParsePacket(encoded)
	if err != nil {
		t.Fatal(err)
	}
	address := decoded.Messages[0].AddressBlocks[0].Objects[0].Address
	if len(address) != 4 || address[0] != 10 || address[3] != 1 {
		t.Fatalf("unexpected aliased decode address: %v", address)
	}
}
