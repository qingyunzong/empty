package smb2

import "testing"

func TestConcurrentDecodeReadOnly(t *testing.T) {
	frame := Frame{Commands: []Command{{
		Command:   CommandSessionSetup,
		Direction: DirectionResponse,
		SessionResponse: &SessionSetupResponse{
			SessionFlags: SessionFlagIsGuest,
			SecurityBlob: []byte("spnego"),
		},
	}}}
	packet, err := MarshalFrame(frame, nil)
	if err != nil {
		t.Fatal(err)
	}

	done := make(chan error, 32)
	for worker := 0; worker < cap(done); worker++ {
		go func() {
			for iteration := 0; iteration < 100; iteration++ {
				decoded, decodeErr := DecodeFrame(packet)
				if decodeErr != nil {
					done <- decodeErr
					return
				}
				if decoded.Commands[0].SessionState() != SessionStateEstablished {
					done <- ErrMalformed
					return
				}
			}
			done <- nil
		}()
	}

	for worker := 0; worker < cap(done); worker++ {
		if err := <-done; err != nil {
			t.Fatal(err)
		}
	}
}
