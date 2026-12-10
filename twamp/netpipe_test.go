package twamp_test

import (
	"errors"
	"io"
	"net"
	"testing"
	"time"

	"prescreen.local/ps-18b048c341/twamp"
)

// TestNetPipeRoundTrip drives the public Encoder/Decoder API over a real
// in-memory full-duplex connection, mirroring a platform control connection.
func TestNetPipeRoundTrip(t *testing.T) {
	client, server := net.Pipe()
	defer client.Close()
	defer server.Close()

	greeting, err := twamp.NewServerGreeting(twamp.ModeUnauthenticated,
		make([]byte, 16), make([]byte, 16), 1000)
	if err != nil {
		t.Fatal(err)
	}
	clientResp, err := twamp.NewClientResponse(twamp.ModeUnauthenticated, nil, nil, nil)
	if err != nil {
		t.Fatal(err)
	}
	serverStart, err := twamp.NewServerStart(twamp.AcceptOK, nil, twamp.NewTimestamp(time.Now()))
	if err != nil {
		t.Fatal(err)
	}
	request, err := twamp.NewRequestSession(twamp.IPVersion4, 40000, 862,
		[]byte{10, 0, 0, 1}, []byte{10, 0, 0, 2},
		twamp.Timestamp{Seconds: 1}, twamp.Timestamp{Seconds: 10})
	if err != nil {
		t.Fatal(err)
	}
	accept, err := twamp.NewAcceptSession(twamp.AcceptOK, 40001, make([]byte, 16), nil)
	if err != nil {
		t.Fatal(err)
	}
	start, err := twamp.NewStartSessions(1, nil)
	if err != nil {
		t.Fatal(err)
	}
	stop, err := twamp.NewStopSessions(1, nil)
	if err != nil {
		t.Fatal(err)
	}
	script := []twamp.Message{greeting, clientResp, serverStart, request, accept, start, stop}

	serverErr := make(chan error, 1)
	go func() {
		defer server.Close()
		enc := twamp.NewEncoder(server)
		for _, msg := range script {
			if err := enc.Encode(msg); err != nil {
				serverErr <- err
				return
			}
		}
		serverErr <- nil
	}()

	dec := twamp.NewDecoder(client, twamp.WithProfile(twamp.ProfileCanonical))
	var got []twamp.Kind
	for {
		msg, err := dec.Decode()
		if err != nil {
			if errors.Is(err, io.EOF) {
				break
			}
			t.Fatalf("decode: %v", err)
		}
		got = append(got, msg.Kind())
	}
	want := []twamp.Kind{
		twamp.KindServerGreeting, twamp.KindClientResponse, twamp.KindServerStart,
		twamp.KindRequestSession, twamp.KindAcceptSession, twamp.KindStartSessions, twamp.KindStopSessions,
	}
	if len(got) != len(want) {
		t.Fatalf("got %d messages %v, want %d", len(got), got, len(want))
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("message %d kind=%v want %v", i, got[i], want[i])
		}
	}
	if err := <-serverErr; err != nil {
		t.Fatalf("server encode: %v", err)
	}
}
