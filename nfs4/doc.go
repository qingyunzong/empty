// Package nfs4 provides strict, high-throughput codecs for NFSv4.2
// COMPOUND requests and responses.
//
// The package builds on prescreen.local/ps-ffec415cd7/xdr and covers:
//
//   - COMPOUND4args and COMPOUND4res arrays with an operation-count cap;
//   - NFSv4 attribute bitmap4 decoding, bit indexing, and fattr4 values;
//   - stateid4 encoding/decoding and special state IDs;
//   - LAYOUTGET4args, layout4/layout_content4, and LAYOUTGET results;
//   - common PUTFH, GETATTR, LOOKUP, READ, WRITE, CLOSE, and COMMIT ops;
//   - RPCv2 CALL/REPLY envelopes and TCP RPC record markers.
//
// Decoders never allocate a slice from an untrusted length before checking
// the encoded size against the remaining packet. Padding is validated as
// zero, enum discriminators are checked, and protocol arrays are bounded.
//
// Basic request example:
//
//	request := &nfs4.CompoundRequest{
//	    Tag:          "gateway",
//	    MinorVersion: 2,
//	    Ops: []nfs4.RequestOperation{
//	        nfs4.NewPutFHRequest(handle),
//	        &nfs4.GetAttrArgs{Request: nfs4.CommonAttributeBitmap()},
//	    },
//	}
//	packet, err := request.Encode()
//	decoded, err := nfs4.DecodeCompoundRequest(packet)
package nfs4
