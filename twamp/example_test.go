package twamp_test

import (
	"bytes"
	"fmt"

	"prescreen.local/ps-18b048c341/twamp"
)

// ExampleDecoder shows the intended import-and-decode flow: encode a canonical
// TWAMP-Control script, then stream-decode it with chunk-independent framing.
func ExampleDecoder() {
	greeting, _ := twamp.NewServerGreeting(
		twamp.ModeUnauthenticated,
		bytes.Repeat([]byte{0x11}, 16),
		bytes.Repeat([]byte{0x22}, 16), 1000)
	client, _ := twamp.NewClientResponse(twamp.ModeUnauthenticated, nil, nil, nil)
	serverStart, _ := twamp.NewServerStart(twamp.AcceptOK, nil, twamp.Timestamp{Seconds: 1700000000})
	request, _ := twamp.NewRequestSession(
		twamp.IPVersion4, 40000, 862,
		[]byte{10, 0, 0, 1}, []byte{10, 0, 0, 2},
		twamp.Timestamp{Seconds: 1}, twamp.Timestamp{Seconds: 10})
	accept, _ := twamp.NewAcceptSession(twamp.AcceptOK, 40001, bytes.Repeat([]byte{0x77}, 16), nil)
	start, _ := twamp.NewStartSessions(1, nil)
	stop, _ := twamp.NewStopSessions(1, nil)

	var wire bytes.Buffer
	encoder := twamp.NewEncoder(&wire)
	for _, msg := range []twamp.Message{greeting, client, serverStart, request, accept, start, stop} {
		if err := encoder.Encode(msg); err != nil {
			panic(err)
		}
	}

	decoder := twamp.NewDecoder(bytes.NewReader(wire.Bytes()), twamp.WithProfile(twamp.ProfileCanonical))
	for {
		msg, err := decoder.Decode()
		if err != nil {
			break // io.EOF at the end of the script
		}
		fmt.Println(msg.Kind())
	}

	// Output:
	// ServerGreeting
	// ClientResponse
	// ServerStart
	// Request-TW-Session
	// Accept-Session
	// Start-Sessions
	// Stop-Sessions
}
