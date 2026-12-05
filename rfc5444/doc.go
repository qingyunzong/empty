// Package rfc5444 implements bidirectional encoding and decoding for the
// RFC 5444 Generalized MANET Packet/Message Format used by OLSRv2, NHDP,
// DLEP and related control planes.
//
// The codec covers packet headers and packet TLV blocks, message headers
// and message TLV blocks, compressed address blocks, prefix lengths, and
// address-block TLV index/range/multi-value mappings. It depends only on
// the Go standard library.
//
// Typical decoding:
//
//	packet, err := rfc5444.DecodePacket(wireBytes)
//	if err != nil {
//	    return err
//	}
//	for _, message := range packet.Messages {
//	    for _, block := range message.AddressBlocks {
//	        for _, object := range block.Objects {
//	            // object.Address and object.PrefixLength
//	        }
//	    }
//	}
//
// Typical encoding starts with NewAddressBlock, attaches TLVs, places the
// block in a Message, places messages in a Packet, and calls Packet.Encode.
package rfc5444
