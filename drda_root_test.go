package drda_test

import (
	"bytes"
	"errors"
	"testing"

	drda "prescreen.local/ps-fb9725c594"
)

func TestRootModuleImportFacade(t *testing.T) {
	original := []byte{0x00, 0x06, drda.Magic, 0x02, 0x00, 0x00}
	frames, err := drda.ParseStream(original)
	if err != nil {
		t.Fatalf("root ParseStream: %v", err)
	}
	if len(frames) != 1 || frames[0].Type != drda.DSSReply {
		t.Fatalf("unexpected frames: %+v", frames)
	}
	encoded, err := drda.EncodeFrames(frames)
	if err != nil {
		t.Fatalf("root EncodeFrames: %v", err)
	}
	if !bytes.Equal(encoded, original) {
		t.Fatalf("root facade round trip mismatch: %X", encoded)
	}

	_, err = drda.ParseStream([]byte{0x00, 0x06, 0x00, 0x02, 0x00, 0x00})
	var protocolErr *drda.ProtocolError
	if !errors.As(err, &protocolErr) || protocolErr.Code != drda.CodeBadMagic {
		t.Fatalf("root alias error mismatch: %v", err)
	}
}
