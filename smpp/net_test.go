package smpp_test

import (
	"bytes"
	"fmt"
	"net"
	"testing"
	"time"

	"prescreen.local/ps-5199108a7a/smpp"
)

func TestNetPipeGatewayLoop(t *testing.T) {
	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	frames := [][]byte{
		mustEncodeMessage(t, sampleMessage(smpp.CommandSubmitSM), 101),
		mustEncodeMessage(t, sampleMessage(smpp.CommandDeliverSM), 102),
		genericFrame(smpp.CommandEnquireLink, 103, nil),
	}

	serverDone := make(chan error, 1)
	go func() {
		decoder := smpp.NewDecoder(serverConn)
		for index, want := range frames {
			pdu, err := decoder.ReadPDU()
			if err != nil {
				serverDone <- fmt.Errorf("read frame %d: %w", index, err)
				return
			}
			if !bytes.Equal(pdu.Raw, want) {
				serverDone <- fmt.Errorf("frame %d bytes mismatch", index)
				return
			}
		}
		serverDone <- nil
	}()

	writer := smpp.NewWriter(clientConn)
	for _, frame := range frames {
		pdu, err := smpp.DecodePDU(frame)
		if err != nil {
			t.Fatalf("DecodePDU before write: %v", err)
		}
		if err := writer.WritePDU(pdu); err != nil {
			t.Fatalf("Writer.WritePDU: %v", err)
		}
	}

	select {
	case err := <-serverDone:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("net.Pipe gateway loop timed out")
	}
}
