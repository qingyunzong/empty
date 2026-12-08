package nfs4_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math"
	"sync"
	"testing"

	"prescreen.local/ps-ffec415cd7/nfs4"
	"prescreen.local/ps-ffec415cd7/xdr"
)

func testStateID() nfs4.StateID {
	return nfs4.StateID{
		SeqID: 0x12345678,
		Other: [12]byte{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12},
	}
}

func testFileHandle() nfs4.FileHandle {
	return nfs4.FileHandle([]byte{
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
	})
}

func sampleRequest() *nfs4.CompoundRequest {
	closeOnReturn := nfs4.AttributeBitmap{}
	if err := closeOnReturn.Set(nfs4.AttrType); err != nil {
		panic(err)
	}
	if err := closeOnReturn.Set(nfs4.AttrSize); err != nil {
		panic(err)
	}
	return &nfs4.CompoundRequest{
		Tag:          "gateway-compound",
		MinorVersion: 2,
		Ops: []nfs4.RequestOperation{
			nfs4.NewPutFHRequest(testFileHandle()),
			&nfs4.GetAttrArgs{Request: nfs4.CommonAttributeBitmap()},
			&nfs4.LookupArgs{Name: "data.bin"},
			&nfs4.ReadArgs{StateID: testStateID(), Offset: 4096, Count: 4096},
			&nfs4.LayoutGetArgs{
				Signal:        true,
				StateID:       testStateID(),
				LayoutType:    nfs4.LayoutNFSv41Files,
				IOMode:        nfs4.LayoutIORW,
				MaxCount:      1 << 20,
				ReturnOnClose: closeOnReturn,
				Offset:        0,
				Length:        1 << 30,
				MinLength:     4096,
			},
		},
	}
}

func sampleResponse() *nfs4.CompoundResponse {
	attributes := nfs4.CommonAttributeBitmap()
	layoutBody := []byte{0xde, 0xad, 0xbe, 0xef, 0x00, 0x01, 0x02, 0x03}
	return &nfs4.CompoundResponse{
		Status: nfs4.StatusOK,
		Tag:    "gateway-compound",
		Results: []nfs4.ResultOperation{
			&nfs4.StatusResult{Op: nfs4.OpPutFH, Status: nfs4.StatusOK},
			&nfs4.GetAttrResult{
				Status:     nfs4.StatusOK,
				Attributes: &nfs4.Fattr{Mask: attributes, Values: []byte("XDR-ATTR-VALUES")},
			},
			&nfs4.FileHandleResult{Op: nfs4.OpLookup, Status: nfs4.StatusOK, Handle: testFileHandle()},
			&nfs4.ReadResult{Status: nfs4.StatusOK, EOF: false, Data: []byte("read-data")},
			&nfs4.WriteResult{Status: nfs4.StatusOK, Count: 9, Committed: nfs4.StableDataSync},
			&nfs4.CloseResult{Status: nfs4.StatusOK, StateID: testStateID()},
			&nfs4.LayoutGetResult{
				Status: nfs4.StatusOK,
				OK: &nfs4.LayoutGetOK{
					ReturnOnClose: true,
					StateID:       testStateID(),
					Layout: nfs4.Layout{
						Offset: 0,
						Length: 8192,
						IOMode: nfs4.LayoutIORead,
						Content: nfs4.LayoutContent{
							Type: nfs4.LayoutNFSv41Files,
							Body: layoutBody,
						},
					},
				},
			},
		},
	}
}

func regularRequest() *nfs4.CompoundRequest {
	mask := nfs4.AttributeBitmap{}
	for _, attribute := range []uint32{nfs4.AttrType, nfs4.AttrChange, nfs4.AttrSize, nfs4.AttrMode} {
		if err := mask.Set(attribute); err != nil {
			panic(err)
		}
	}
	return &nfs4.CompoundRequest{
		Tag:          "metadata",
		MinorVersion: 2,
		Ops: []nfs4.RequestOperation{
			nfs4.NewPutFHRequest(testFileHandle()),
			&nfs4.GetAttrArgs{Request: mask},
		},
	}
}

func mustEncodeRequest(t testing.TB, request *nfs4.CompoundRequest) []byte {
	t.Helper()
	data, err := request.Encode()
	if err != nil {
		t.Fatalf("encode request: %v", err)
	}
	return data
}

func TestCompoundRequestRoundTripCanonical(t *testing.T) {
	original := sampleRequest()
	encoded := mustEncodeRequest(t, original)
	decoded, err := nfs4.DecodeCompoundRequest(encoded)
	if err != nil {
		t.Fatalf("decode request: %v", err)
	}
	if decoded.Tag != original.Tag || decoded.MinorVersion != original.MinorVersion {
		t.Fatalf("header = %q/%d, want %q/2", decoded.Tag, decoded.MinorVersion, original.Tag)
	}
	if len(decoded.Ops) != len(original.Ops) {
		t.Fatalf("op count = %d, want %d", len(decoded.Ops), len(original.Ops))
	}
	if putFH, ok := decoded.Ops[0].(*nfs4.FileHandleRequest); !ok || putFH.Op != nfs4.OpPutFH {
		t.Fatalf("op 0 = %T", decoded.Ops[0])
	} else if !bytes.Equal(putFH.Handle, testFileHandle()) {
		t.Fatalf("handle = %x", putFH.Handle)
	}
	getAttr, ok := decoded.Ops[1].(*nfs4.GetAttrArgs)
	if !ok {
		t.Fatalf("op 1 = %T", decoded.Ops[1])
	}
	if !getAttr.Request.Has(nfs4.AttrFSLayoutTypes) || !getAttr.Request.Has(nfs4.AttrMode) {
		t.Fatalf("bitmap missing expected attributes: %v", getAttr.Request.Attributes())
	}
	lookup, ok := decoded.Ops[2].(*nfs4.LookupArgs)
	if !ok || lookup.Name != "data.bin" {
		t.Fatalf("lookup = %+v, ok=%v", decoded.Ops[2], ok)
	}
	read, ok := decoded.Ops[3].(*nfs4.ReadArgs)
	if !ok || read.Offset != 4096 || read.Count != 4096 || read.StateID != testStateID() {
		t.Fatalf("read = %+v, ok=%v", decoded.Ops[3], ok)
	}
	layoutGet, ok := decoded.Ops[4].(*nfs4.LayoutGetArgs)
	if !ok {
		t.Fatalf("op 4 = %T", decoded.Ops[4])
	}
	if layoutGet.LayoutType != nfs4.LayoutNFSv41Files || layoutGet.IOMode != nfs4.LayoutIORW ||
		layoutGet.MaxCount != 1<<20 || layoutGet.Length != 1<<30 || layoutGet.MinLength != 4096 {
		t.Fatalf("layout args mismatch: %+v", layoutGet)
	}
	if !layoutGet.ReturnOnClose.Has(nfs4.AttrSize) {
		t.Fatalf("return-on-close bitmap = %v", layoutGet.ReturnOnClose)
	}

	reencoded, err := decoded.Encode()
	if err != nil {
		t.Fatalf("re-encode decoded request: %v", err)
	}
	if !bytes.Equal(encoded, reencoded) {
		t.Fatalf("request encoding is not canonical\nfirst:  %x\nsecond: %x", encoded, reencoded)
	}
}

func TestCompoundResponseRoundTripCanonical(t *testing.T) {
	original := sampleResponse()
	encoded, err := original.Encode()
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := nfs4.DecodeCompoundResponse(encoded)
	if err != nil {
		t.Fatalf("decode response: %v", err)
	}
	if decoded.Status != nfs4.StatusOK || decoded.Tag != original.Tag || len(decoded.Results) != 7 {
		t.Fatalf("response header/count = %+v", decoded)
	}
	getAttr := decoded.Results[1].(*nfs4.GetAttrResult)
	if getAttr.Attributes == nil || !getAttr.Attributes.Mask.Has(nfs4.AttrSize) ||
		string(getAttr.Attributes.Values) != "XDR-ATTR-VALUES" {
		t.Fatalf("getattr result = %+v", getAttr)
	}
	lookup := decoded.Results[2].(*nfs4.FileHandleResult)
	if lookup.Status != nfs4.StatusOK || !bytes.Equal(lookup.Handle, testFileHandle()) {
		t.Fatalf("lookup result = %+v", lookup)
	}
	read := decoded.Results[3].(*nfs4.ReadResult)
	if read.EOF || string(read.Data) != "read-data" {
		t.Fatalf("read result = %+v", read)
	}
	write := decoded.Results[4].(*nfs4.WriteResult)
	if write.Count != 9 || write.Committed != nfs4.StableDataSync {
		t.Fatalf("write result = %+v", write)
	}
	closeResult := decoded.Results[5].(*nfs4.CloseResult)
	if closeResult.StateID != testStateID() {
		t.Fatalf("close stateid = %+v", closeResult.StateID)
	}
	layoutResult := decoded.Results[6].(*nfs4.LayoutGetResult)
	if layoutResult.OK == nil || layoutResult.OK.Layout.Content.Type != nfs4.LayoutNFSv41Files ||
		!bytes.Equal(layoutResult.OK.Layout.Content.Body, []byte{0xde, 0xad, 0xbe, 0xef, 0, 1, 2, 3}) {
		t.Fatalf("layout result = %+v", layoutResult)
	}
	reencoded, err := decoded.Encode()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(encoded, reencoded) {
		t.Fatalf("response encoding is not canonical\nfirst:  %x\nsecond: %x", encoded, reencoded)
	}
}

func TestCompoundErrorArmsRoundTrip(t *testing.T) {
	response := &nfs4.CompoundResponse{
		Status: nfs4.StatusNoEnt,
		Tag:    "error",
		Results: []nfs4.ResultOperation{
			&nfs4.GetAttrResult{Status: nfs4.StatusNoEnt},
			&nfs4.LayoutGetResult{
				Status:   nfs4.StatusLayoutTryLater,
				TryLater: &nfs4.LayoutTryLater{WillSignalLayoutAvailable: true},
			},
		},
	}
	encoded, err := response.Encode()
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := nfs4.DecodeCompoundResponse(encoded)
	if err != nil {
		t.Fatal(err)
	}
	getAttr := decoded.Results[0].(*nfs4.GetAttrResult)
	if getAttr.Status != nfs4.StatusNoEnt || getAttr.Attributes != nil {
		t.Fatalf("error getattr = %+v", getAttr)
	}
	layout := decoded.Results[1].(*nfs4.LayoutGetResult)
	if layout.Status != nfs4.StatusLayoutTryLater || layout.TryLater == nil ||
		!layout.TryLater.WillSignalLayoutAvailable || layout.OK != nil {
		t.Fatalf("layout try-later = %+v", layout)
	}
	reencoded, err := decoded.Encode()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(encoded, reencoded) {
		t.Fatal("error arm encoding changed")
	}
}

func TestStateIDSpecialValues(t *testing.T) {
	if !nfs4.StateIDAnonymous.IsAnonymous() || nfs4.StateIDAll.IsAnonymous() {
		t.Fatal("anonymous stateid detection failed")
	}
	if !nfs4.StateIDAll.IsAll() || nfs4.StateIDAnonymous.IsAll() {
		t.Fatal("all-state stateid detection failed")
	}
	encoded := testStateID().Bytes()
	if len(encoded) != 16 {
		t.Fatalf("stateid wire length = %d", len(encoded))
	}
	decoded, err := nfs4.DecodeStateID(xdr.NewReader(encoded))
	if err != nil || decoded != testStateID() {
		t.Fatalf("stateid round trip = %+v, %v", decoded, err)
	}
}

func TestAttributeBitmapBounds(t *testing.T) {
	var bitmap nfs4.AttributeBitmap
	if err := bitmap.Set(nfs4.AttrSecLabel); err != nil {
		t.Fatal(err)
	}
	if !bitmap.Has(nfs4.AttrSecLabel) || bitmap.Has(math.MaxUint32) {
		t.Fatal("bitmap high-index lookup is unsafe")
	}
	if err := bitmap.Set(nfs4.MaxAttributeID + 1); !errors.Is(err, xdr.ErrArrayLimit) {
		t.Fatalf("high set error = %v, want ErrArrayLimit", err)
	}

	malicious := make([]byte, 4)
	binary.BigEndian.PutUint32(malicious, math.MaxUint32)
	if _, err := nfs4.DecodeAttributeBitmap(xdr.NewReader(malicious)); !errors.Is(err, xdr.ErrArrayLimit) {
		t.Fatalf("bitmap decode error = %v, want ErrArrayLimit", err)
	}
}

func TestRejectHugeCompoundOperationCount(t *testing.T) {
	requestWriter := xdr.NewWriter()
	if err := requestWriter.WriteString(""); err != nil {
		t.Fatal(err)
	}
	requestWriter.WriteUint32(2)
	requestWriter.WriteUint32(math.MaxUint32)
	_, err := nfs4.DecodeCompoundRequest(requestWriter.Bytes())
	if !errors.Is(err, nfs4.ErrTooManyOps) {
		t.Fatalf("request count error = %v, want ErrTooManyOps", err)
	}

	responseWriter := xdr.NewWriter()
	responseWriter.WriteUint32(0)
	if err := responseWriter.WriteString(""); err != nil {
		t.Fatal(err)
	}
	responseWriter.WriteUint32(math.MaxUint32)
	_, err = nfs4.DecodeCompoundResponse(responseWriter.Bytes())
	if !errors.Is(err, nfs4.ErrTooManyOps) {
		t.Fatalf("response count error = %v, want ErrTooManyOps", err)
	}
}

func TestHugeLengthHeaderRemainsConstantAllocation(t *testing.T) {
	writer := xdr.NewWriter()
	if err := writer.WriteString("t"); err != nil {
		t.Fatal(err)
	}
	writer.WriteUint32(2)
	writer.WriteUint32(1)
	writer.WriteUint32(uint32(nfs4.OpPutFH))
	writer.WriteUint32(math.MaxUint32)
	packet := writer.Bytes()

	var lastErr error
	allocs := testing.AllocsPerRun(100, func() {
		_, lastErr = nfs4.DecodeCompoundRequest(packet)
	})
	if !errors.Is(lastErr, xdr.ErrTruncated) {
		t.Fatalf("error = %v, want ErrTruncated", lastErr)
	}
	if allocs > 20 {
		t.Fatalf("AllocPerRun = %.2f; malicious length path must stay O(1)", allocs)
	}
}

func TestRejectNonZeroPaddingInCompound(t *testing.T) {
	writer := xdr.NewWriter()
	if err := writer.WriteString("t"); err != nil {
		t.Fatal(err)
	}
	writer.WriteUint32(2)
	writer.WriteUint32(1)
	writer.WriteUint32(uint32(nfs4.OpPutFH))
	writer.WriteUint32(1)
	writer.AppendRaw([]byte{'A', 1, 0, 0})
	_, err := nfs4.DecodeCompoundRequest(writer.Bytes())
	if !errors.Is(err, xdr.ErrNonZeroPadding) {
		t.Fatalf("error = %v, want ErrNonZeroPadding", err)
	}
}

func TestRejectIllegalCompoundDiscriminator(t *testing.T) {
	writer := xdr.NewWriter()
	if err := writer.WriteString(""); err != nil {
		t.Fatal(err)
	}
	writer.WriteUint32(2)
	writer.WriteUint32(1)
	writer.WriteUint32(424242)
	_, err := nfs4.DecodeCompoundRequest(writer.Bytes())
	if !errors.Is(err, nfs4.ErrInvalidOp) {
		t.Fatalf("request discriminator error = %v, want ErrInvalidOp", err)
	}

	response := xdr.NewWriter()
	response.WriteUint32(0)
	if err := response.WriteString(""); err != nil {
		t.Fatal(err)
	}
	response.WriteUint32(1)
	response.WriteUint32(424242)
	response.WriteUint32(0)
	_, err = nfs4.DecodeCompoundResponse(response.Bytes())
	if !errors.Is(err, nfs4.ErrInvalidOp) {
		t.Fatalf("response discriminator error = %v, want ErrInvalidOp", err)
	}
}

func TestRejectIllegalLayoutDiscriminators(t *testing.T) {
	writer := xdr.NewWriter()
	writer.WriteBool(true)
	testStateID().EncodeXDR(writer)
	writer.WriteUint32(999)
	writer.WriteUint32(uint32(nfs4.LayoutIORW))
	writer.WriteUint32(1024)
	writer.WriteUint32(0)
	writer.WriteUint64(0)
	writer.WriteUint64(0)
	writer.WriteUint64(0)
	_, err := nfs4.DecodeLayoutGetArgs(xdr.NewReader(writer.Bytes()))
	if !errors.Is(err, nfs4.ErrInvalidLayoutType) {
		t.Fatalf("layout type error = %v", err)
	}

	modeWriter := xdr.NewWriter()
	modeWriter.WriteBool(false)
	testStateID().EncodeXDR(modeWriter)
	modeWriter.WriteUint32(uint32(nfs4.LayoutBlockVolume))
	modeWriter.WriteUint32(999)
	modeWriter.WriteUint32(1024)
	modeWriter.WriteUint32(0)
	modeWriter.WriteUint64(0)
	modeWriter.WriteUint64(0)
	modeWriter.WriteUint64(0)
	_, err = nfs4.DecodeLayoutGetArgs(xdr.NewReader(modeWriter.Bytes()))
	if !errors.Is(err, nfs4.ErrInvalidLayoutMode) {
		t.Fatalf("layout mode error = %v", err)
	}
}

func TestRPCCompoundAndRecordRoundTrip(t *testing.T) {
	rpcRequest, err := nfs4.EncodeRPCCompoundRequest(sampleRequest(), 0x1234)
	if err != nil {
		t.Fatal(err)
	}
	decodedRequest, err := nfs4.DecodeRPCCompoundRequest(rpcRequest)
	if err != nil {
		t.Fatalf("decode RPC request: %v", err)
	}
	if decodedRequest.Tag != "gateway-compound" || len(decodedRequest.Ops) != 5 {
		t.Fatalf("RPC request decoded = %+v", decodedRequest)
	}

	rpcResponse, err := nfs4.EncodeRPCCompoundResponse(sampleResponse(), 0x1234)
	if err != nil {
		t.Fatal(err)
	}
	decodedResponse, err := nfs4.DecodeRPCCompoundResponse(rpcResponse)
	if err != nil {
		t.Fatalf("decode RPC response: %v", err)
	}
	if decodedResponse.Tag != "gateway-compound" || len(decodedResponse.Results) != 7 {
		t.Fatalf("RPC response decoded = %+v", decodedResponse)
	}

	record, err := nfs4.EncodeRPCRecord(rpcRequest)
	if err != nil {
		t.Fatal(err)
	}
	last, length, markerSize, err := nfs4.DecodeRPCRecordMarker(record)
	if err != nil || !last || markerSize != 4 || length != len(rpcRequest) {
		t.Fatalf("record marker = last=%v length=%d size=%d err=%v", last, length, markerSize, err)
	}
	if !bytes.Equal(record[4:], rpcRequest) {
		t.Fatal("record payload mismatch")
	}
}

func TestConcurrentCompoundCodec(t *testing.T) {
	request := sampleRequest()
	response := sampleResponse()
	requestPacket := mustEncodeRequest(t, request)
	responsePacket, err := response.Encode()
	if err != nil {
		t.Fatal(err)
	}

	const goroutines = 16
	const iterations = 100
	var wg sync.WaitGroup
	for worker := 0; worker < goroutines; worker++ {
		wg.Add(1)
		go func(workerID int) {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				encoded, err := request.Encode()
				if err != nil {
					t.Errorf("worker %d encode request: %v", workerID, err)
					return
				}
				decoded, err := nfs4.DecodeCompoundRequest(encoded)
				if err != nil {
					t.Errorf("worker %d decode request: %v", workerID, err)
					return
				}
				if len(decoded.Ops) != 5 {
					t.Errorf("worker %d op count = %d", workerID, len(decoded.Ops))
					return
				}
				if _, err := nfs4.DecodeCompoundRequest(requestPacket); err != nil {
					t.Errorf("worker %d shared packet decode: %v", workerID, err)
					return
				}
				decodedResponse, err := nfs4.DecodeCompoundResponse(responsePacket)
				if err != nil {
					t.Errorf("worker %d decode response: %v", workerID, err)
					return
				}
				if len(decodedResponse.Results) != 7 {
					t.Errorf("worker %d result count = %d", workerID, len(decodedResponse.Results))
					return
				}
				rpcRequest, err := nfs4.EncodeRPCCompoundRequest(decoded, uint32(workerID*1000+i))
				if err != nil {
					t.Errorf("worker %d RPC encode: %v", workerID, err)
					return
				}
				if _, err := nfs4.DecodeRPCCompoundRequest(rpcRequest); err != nil {
					t.Errorf("worker %d RPC decode: %v", workerID, err)
					return
				}
			}
		}(worker)
	}
	wg.Wait()
}
