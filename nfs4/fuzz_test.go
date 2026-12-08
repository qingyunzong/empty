package nfs4_test

import (
	"bytes"
	"reflect"
	"testing"

	"prescreen.local/ps-ffec415cd7/nfs4"
	"prescreen.local/ps-ffec415cd7/xdr"
)

func FuzzCompoundRequestDecode(f *testing.F) {
	f.Add(mustEncodeRequest(f, sampleRequest()))
	f.Add(mustEncodeRequest(f, regularRequest()))

	maliciousCount := xdr.NewWriter()
	_ = maliciousCount.WriteString("")
	maliciousCount.WriteUint32(2)
	maliciousCount.WriteUint32(0xffffffff)
	f.Add(maliciousCount.Bytes())

	f.Fuzz(func(t *testing.T, data []byte) {
		request, err := nfs4.DecodeCompoundRequest(data)
		if err != nil {
			return
		}
		encoded, err := request.Encode()
		if err != nil {
			t.Fatalf("encode decoded request: %v", err)
		}
		again, err := nfs4.DecodeCompoundRequest(encoded)
		if err != nil {
			t.Fatalf("decode re-encoded request: %v", err)
		}
		encodedAgain, err := again.Encode()
		if err != nil {
			t.Fatalf("re-encode request: %v", err)
		}
		if !bytes.Equal(encoded, encodedAgain) {
			t.Fatal("request codec is not deterministic")
		}
	})
}

func FuzzCompoundResponseDecode(f *testing.F) {
	responsePacket, err := sampleResponse().Encode()
	if err != nil {
		f.Fatal(err)
	}
	f.Add(responsePacket)

	errorResponse := &nfs4.CompoundResponse{
		Status: nfs4.StatusBadXDR,
		Tag:    "fuzz",
		Results: []nfs4.ResultOperation{
			&nfs4.GetAttrResult{Status: nfs4.StatusBadXDR},
			&nfs4.LayoutGetResult{Status: nfs4.StatusLayoutTryLater, TryLater: &nfs4.LayoutTryLater{}},
		},
	}
	errorPacket, err := errorResponse.Encode()
	if err != nil {
		f.Fatal(err)
	}
	f.Add(errorPacket)

	f.Fuzz(func(t *testing.T, data []byte) {
		response, err := nfs4.DecodeCompoundResponse(data)
		if err != nil {
			return
		}
		encoded, err := response.Encode()
		if err != nil {
			t.Fatalf("encode decoded response: %v", err)
		}
		again, err := nfs4.DecodeCompoundResponse(encoded)
		if err != nil {
			t.Fatalf("decode re-encoded response: %v", err)
		}
		encodedAgain, err := again.Encode()
		if err != nil {
			t.Fatalf("re-encode response: %v", err)
		}
		if !bytes.Equal(encoded, encodedAgain) {
			t.Fatal("response codec is not deterministic")
		}
	})
}

func FuzzAttributeBitmap(f *testing.F) {
	f.Add([]byte{0, 0, 0, 0})
	seed := xdr.NewWriter()
	seed.WriteUint32(2)
	seed.WriteUint32(0x80000000)
	seed.WriteUint32(0x00000001)
	f.Add(seed.Bytes())

	f.Fuzz(func(t *testing.T, data []byte) {
		bitmap, err := nfs4.DecodeAttributeBitmap(xdr.NewReader(data))
		if err != nil {
			return
		}
		encoded := xdr.NewWriter()
		if err := bitmap.EncodeXDR(encoded); err != nil {
			t.Fatal(err)
		}
		decoded, err := nfs4.DecodeAttributeBitmap(xdr.NewReader(encoded.Bytes()))
		if err != nil {
			t.Fatal(err)
		}
		if !reflect.DeepEqual([]uint32(bitmap), []uint32(decoded)) {
			t.Fatalf("bitmap mismatch: %v vs %v", bitmap, decoded)
		}
	})
}

func FuzzLayoutGetArgs(f *testing.F) {
	request := sampleRequest()
	layoutArgs := request.Ops[4].(*nfs4.LayoutGetArgs)
	seedWriter := xdr.NewWriter()
	if err := layoutArgs.EncodeArgs(seedWriter); err != nil {
		f.Fatal(err)
	}
	f.Add(seedWriter.Bytes())

	f.Fuzz(func(t *testing.T, data []byte) {
		args, err := nfs4.DecodeLayoutGetArgs(xdr.NewReader(data))
		if err != nil {
			return
		}
		encoded := xdr.NewWriter()
		if err := args.EncodeArgs(encoded); err != nil {
			t.Fatal(err)
		}
		again, err := nfs4.DecodeLayoutGetArgs(xdr.NewReader(encoded.Bytes()))
		if err != nil {
			t.Fatal(err)
		}
		encodedAgain := xdr.NewWriter()
		if err := again.EncodeArgs(encodedAgain); err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(encoded.Bytes(), encodedAgain.Bytes()) {
			t.Fatal("LAYOUTGET arguments are not deterministic")
		}
	})
}

func FuzzRPCCallDecode(f *testing.F) {
	rpcPacket, err := nfs4.EncodeRPCCompoundRequest(regularRequest(), 1)
	if err != nil {
		f.Fatal(err)
	}
	f.Add(rpcPacket)
	f.Fuzz(func(t *testing.T, data []byte) {
		call, err := nfs4.DecodeRPCCall(data)
		if err != nil {
			return
		}
		if call == nil {
			t.Fatal("nil call without error")
		}
	})
}
