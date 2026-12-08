package bgp

import (
	"bytes"
	"errors"
	"io"
	"sync"
	"testing"
)

func requireBGPError(t *testing.T, err error, action Action, code, subcode, attrType uint8) *BGPError {
	t.Helper()
	if err == nil {
		t.Fatal("expected classified BGP error, got nil")
	}
	var bgpErr *BGPError
	if !errors.As(err, &bgpErr) {
		t.Fatalf("expected *BGPError, got %T: %v", err, err)
	}
	if bgpErr.Action != action {
		t.Fatalf("action=%s, want %s; error=%v", bgpErr.Action, action, bgpErr)
	}
	if bgpErr.ErrorCode != code || bgpErr.Subcode != subcode || bgpErr.AttributeType != attrType {
		t.Fatalf("classification code/subcode/attr=%d/%d/%d, want %d/%d/%d; error=%v",
			bgpErr.ErrorCode, bgpErr.Subcode, bgpErr.AttributeType, code, subcode, attrType, bgpErr)
	}
	return bgpErr
}

func TestOpenRoundTripAS4AndCapabilities(t *testing.T) {
	wire := testOpenWire()
	message, err := DecodeMessage(wire)
	if err != nil {
		t.Fatalf("DecodeMessage OPEN: %v", err)
	}
	if message.Type != TypeOpen || message.Open == nil {
		t.Fatalf("unexpected message: %#v", message)
	}
	open := message.Open
	if open.Version != 4 || open.MyAS != ASTrans || open.FourOctetASN != 650000 {
		t.Fatalf("unexpected AS fields: version=%d myAS=%d as4=%d", open.Version, open.MyAS, open.FourOctetASN)
	}
	if !open.AS4Supported() || open.LogicalASN() != 650000 {
		t.Fatalf("AS4 capability not decoded: %#v", open.Capabilities)
	}
	mpCaps := open.MPCapabilities()
	if len(mpCaps) != 1 || mpCaps[0] != (MPCapability{AFI: AFIIPv6, SAFI: SAFIUnicast}) {
		t.Fatalf("MP capabilities=%#v", mpCaps)
	}
	if len(open.Parameters) != 1 || open.Parameters[0].Type != 2 {
		t.Fatalf("Capabilities optional parameter not preserved: %#v", open.Parameters)
	}

	encoded, err := message.Encode()
	if err != nil {
		t.Fatalf("Encode decoded OPEN: %v", err)
	}
	if !bytes.Equal(encoded, wire) {
		t.Fatalf("OPEN round-trip bytes differ\nwant %x\n got %x", wire, encoded)
	}
}

func TestUpdateRoundTripFourByteASPath(t *testing.T) {
	wire := testUpdateWire()
	message, err := DecodeMessage(wire)
	if err != nil {
		t.Fatalf("DecodeMessage UPDATE: %v", err)
	}
	update := message.Update
	if update == nil {
		t.Fatal("missing Update body")
	}
	if len(update.WithdrawnRoutes) != 1 || update.WithdrawnRoutes[0].String() != "10.0.0.9/32" {
		t.Fatalf("withdrawn=%#v", update.WithdrawnRoutes)
	}
	if len(update.NLRI) != 2 || update.NLRI[0].String() != "10.0.0.0/24" || update.NLRI[1].String() != "10.0.0.1/32" {
		t.Fatalf("NLRI=%#v", update.NLRI)
	}
	if update.ASPath == nil || update.ASPath.Width != 4 || len(update.ASPath.Segments) != 1 {
		t.Fatalf("AS_PATH=%#v", update.ASPath)
	}
	asns := update.ASPath.Segments[0].ASNs
	if len(asns) != 2 || asns[0] != 650000 || asns[1] != 650001 {
		t.Fatalf("ASNs=%v", asns)
	}
	if update.MED != 100 || update.LocalPref != 200 || len(update.Communities) != 1 {
		t.Fatalf("typed attributes not decoded: MED=%d LP=%d communities=%v",
			update.MED, update.LocalPref, update.Communities)
	}

	encoded, err := message.Encode()
	if err != nil {
		t.Fatalf("Encode decoded UPDATE: %v", err)
	}
	if !bytes.Equal(encoded, wire) {
		t.Fatalf("UPDATE round-trip bytes differ\nwant %x\n got %x", wire, encoded)
	}
}

func TestMPReachIPv6RoundTrip(t *testing.T) {
	wire := testMPReachWire()
	message, err := DecodeMessage(wire)
	if err != nil {
		t.Fatalf("DecodeMessage MP_REACH: %v", err)
	}
	mp := message.Update.MPReach
	if mp == nil {
		t.Fatal("missing MP_REACH")
	}
	if mp.AFI != AFIIPv6 || mp.SAFI != SAFIUnicast || len(mp.NextHop) != 16 {
		t.Fatalf("bad MP fixed fields: %#v", mp)
	}
	if len(mp.NLRI) != 2 || mp.NLRI[0].String() != "2001:db8::/64" || mp.NLRI[1].String() != "::1/128" {
		t.Fatalf("MP NLRI=%#v", mp.NLRI)
	}
	encoded, err := message.Encode()
	if err != nil {
		t.Fatalf("Encode MP_REACH: %v", err)
	}
	if !bytes.Equal(encoded, wire) {
		t.Fatalf("MP_REACH round-trip differs\nwant %x\n got %x", wire, encoded)
	}
}

func TestMPUnreachIPv4RoundTrip(t *testing.T) {
	wire := testMPUnreachWire()
	message, err := DecodeMessage(wire)
	if err != nil {
		t.Fatalf("DecodeMessage MP_UNREACH: %v", err)
	}
	mp := message.Update.MPUnreach
	if mp == nil || mp.AFI != AFIIPv4 || mp.SAFI != SAFIUnicast {
		t.Fatalf("bad MP_UNREACH: %#v", mp)
	}
	if len(mp.Withdrawn) != 1 || mp.Withdrawn[0].String() != "192.168.1.0/24" {
		t.Fatalf("MP withdrawn=%#v", mp.Withdrawn)
	}
}

func TestStreamChunkedAndPooledRelease(t *testing.T) {
	stream := append(testOpenWire(), testUpdateWire()...)
	decoder := NewStreamDecoder(&chunkReader{data: stream, size: 1}, WithStreamBufferPool(NewBufferPool()))

	first, err := decoder.Next()
	if err != nil {
		t.Fatalf("first Next: %v", err)
	}
	if first.Type != TypeOpen {
		t.Fatalf("first type=%d", first.Type)
	}
	first.Release()

	second, err := decoder.Next()
	if err != nil {
		t.Fatalf("second Next: %v", err)
	}
	if second.Type != TypeUpdate || second.Update == nil {
		t.Fatalf("second message=%#v", second)
	}
	if len(second.Update.NLRI) != 2 {
		t.Fatalf("streamed NLRI count=%d", len(second.Update.NLRI))
	}
	second.Release()

	if _, err := decoder.Next(); !errors.Is(err, io.EOF) {
		t.Fatalf("expected EOF, got %v", err)
	}
}

func TestStreamEncoderRoundTrip(t *testing.T) {
	var buffer bytes.Buffer
	encoder := NewStreamEncoder(&buffer)
	if err := encoder.WriteMessage(&Message{Type: TypeKeepalive}); err != nil {
		t.Fatal(err)
	}
	if err := encoder.WriteMessage(&Message{Type: TypeOpen, Open: NewOpen(64512, [4]byte{1, 2, 3, 4}, 30)}); err != nil {
		t.Fatal(err)
	}
	if err := encoder.Flush(); err != nil {
		t.Fatal(err)
	}
	decoder := NewStreamDecoder(bytes.NewReader(buffer.Bytes()))
	keepalive, err := decoder.Next()
	if err != nil || keepalive.Type != TypeKeepalive {
		t.Fatalf("keepalive=%#v err=%v", keepalive, err)
	}
	open, err := decoder.Next()
	if err != nil || open.Open == nil || open.Open.MyAS != 64512 {
		t.Fatalf("open=%#v err=%v", open, err)
	}
}

func TestPooledDecoderConcurrent(t *testing.T) {
	wire := testUpdateWire()
	pool := NewBufferPool()
	var waitGroup sync.WaitGroup
	for worker := 0; worker < 8; worker++ {
		waitGroup.Add(1)
		go func() {
			defer waitGroup.Done()
			decoder := NewStreamDecoder(&repeatReader{data: wire}, WithStreamBufferPool(pool))
			for i := 0; i < 250; i++ {
				message, err := decoder.Next()
				if err != nil {
					t.Errorf("concurrent decode: %v", err)
					return
				}
				if len(message.Update.NLRI) != 2 {
					t.Errorf("unexpected NLRI count %d", len(message.Update.NLRI))
				}
				message.Release()
			}
		}()
	}
	waitGroup.Wait()
}
