package main

import (
	"bytes"
	"encoding/json"
	"net"
	"strings"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-0d9bed342c/nsqcodec"
)

func newBufferSink() (*auditSink, *bytes.Buffer) {
	var buf bytes.Buffer
	enc := json.NewEncoder(&buf)
	enc.SetEscapeHTML(false)
	return &auditSink{enc: enc}, &buf
}

// pipeListener is an in-memory net.Listener backed by net.Pipe pairs.
type pipeListener struct {
	conns chan net.Conn
	done  chan struct{}
}

func newPipeListener() *pipeListener {
	return &pipeListener{conns: make(chan net.Conn, 1), done: make(chan struct{})}
}

func (l *pipeListener) Accept() (net.Conn, error) {
	select {
	case conn := <-l.conns:
		return conn, nil
	case <-l.done:
		return nil, net.ErrClosed
	}
}

func (l *pipeListener) Close() error {
	select {
	case <-l.done:
	default:
		close(l.done)
	}
	return nil
}

func (l *pipeListener) Addr() net.Addr { return pipeAddr{} }

type pipeAddr struct{}

func (pipeAddr) Network() string { return "pipe" }
func (pipeAddr) String() string  { return "pipe:audit" }

// TestProxyEndToEnd starts the auditing proxy in front of a scripted fake
// nsqd over in-memory pipes, sends a real client-style magic+PUB, and checks
// that the upstream receives the exact bytes while the audit log contains
// decoded records for both directions.
func TestProxyEndToEnd(t *testing.T) {
	fakeUpstream := func(conn net.Conn) {
		defer conn.Close()
		var received bytes.Buffer
		tmp := make([]byte, 4096)
		for !strings.Contains(received.String(), "PUB ") {
			n, readErr := conn.Read(tmp)
			if n > 0 {
				received.Write(tmp[:n])
			}
			if readErr != nil {
				break
			}
		}
		if !bytes.Contains(received.Bytes(), []byte(nsqcodec.Magic)) ||
			!bytes.Contains(received.Bytes(), []byte("PUB proxy.topic\n")) ||
			!bytes.Contains(received.Bytes(), []byte("hello-proxy")) {
			t.Errorf("upstream received unexpected bytes: %q", received.String())
		}

		if _, err := conn.Write(nsqcodec.EncodeResponse("OK")); err != nil {
			t.Errorf("write response: %v", err)
		}
		id := nsqcodec.MessageID{}
		copy(id[:], "0123456789abcdef")
		if _, err := conn.Write(nsqcodec.EncodeMessageFrame(1700000000000000001, 2, id, []byte("audit-reply"))); err != nil {
			t.Errorf("write message: %v", err)
		}
	}

	sink, auditBuf := newBufferSink()
	listener := newPipeListener()
	proxy := NewProxyWithDialer(listener, sink, func() (net.Conn, error) {
		proxySide, fakeSide := net.Pipe()
		go fakeUpstream(fakeSide)
		return proxySide, nil
	})
	go proxy.acceptLoop()
	defer proxy.Close()

	client, proxyClient := net.Pipe()
	listener.conns <- proxyClient
	defer client.Close()
	defer proxyClient.Close()

	wire := append([]byte(nsqcodec.Magic), nsqcodec.EncodePUB("proxy.topic", []byte("hello-proxy"))...)
	writeErr := make(chan error, 1)
	go func() {
		_, err := client.Write(wire)
		writeErr <- err
	}()

	replyCh := make(chan []byte, 1)
	go func() {
		var accumulated bytes.Buffer
		tmp := make([]byte, 8192)
		for i := 0; i < 32; i++ {
			n, err := client.Read(tmp)
			if n > 0 {
				accumulated.Write(tmp[:n])
				payload := accumulated.Bytes()
				if bytes.Contains(payload, []byte("OK")) && bytes.Contains(payload, []byte("audit-reply")) {
					replyCh <- append([]byte(nil), payload...)
					return
				}
			}
			if err != nil {
				break
			}
		}
		replyCh <- append([]byte(nil), accumulated.Bytes()...)
	}()

	select {
	case err := <-writeErr:
		if err != nil {
			t.Fatalf("client write: %v", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("client write blocked")
	}

	var reply []byte
	select {
	case reply = <-replyCh:
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for forwarded reply")
	}
	if !bytes.Contains(reply, []byte("OK")) || !bytes.Contains(reply, []byte("audit-reply")) {
		t.Fatalf("forwarded server frames missing payload: % x", reply)
	}

	// Wait for the four audit JSONL records (magic, PUB, Response, Message).
	deadline := time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		sink.mu.Lock()
		lines := bytes.Count(auditBuf.Bytes(), []byte{'\n'})
		sink.mu.Unlock()
		if lines >= 4 {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}

	sink.mu.Lock()
	raw := append([]byte(nil), auditBuf.Bytes()...)
	sink.mu.Unlock()

	var events []event
	dec := json.NewDecoder(bytes.NewReader(raw))
	for dec.More() {
		var ev event
		if err := dec.Decode(&ev); err != nil {
			t.Fatalf("decode audit JSONL: %v\nraw=%s", err, raw)
		}
		events = append(events, ev)
	}
	if len(events) < 4 {
		t.Fatalf("expected >=4 audit events, got %d: %s", len(events), raw)
	}

	var sawC2SPUB, sawS2CResponse, sawS2CMessage bool
	for _, ev := range events {
		switch {
		case ev.Direction == "c2s" && ev.Command == nsqcodec.CmdPUB && ev.Topic == "proxy.topic":
			sawC2SPUB = true
			if ev.BodyLen != len("hello-proxy") || ev.BodyB64 == "" {
				t.Errorf("PUB audit event wrong: %+v", ev)
			}
		case ev.Direction == "s2c" && ev.FrameType == "Response" && ev.Line == "OK":
			sawS2CResponse = true
		case ev.Direction == "s2c" && ev.FrameType == "Message" && ev.WireMessageID == "0123456789abcdef":
			sawS2CMessage = true
			if ev.Attempts != 2 || ev.MessageLen != len("audit-reply") {
				t.Errorf("Message audit event wrong: %+v", ev)
			}
		}
	}
	if !sawC2SPUB || !sawS2CResponse || !sawS2CMessage {
		t.Fatalf("missing audit coverage: pub=%v response=%v message=%v\nevents=%s",
			sawC2SPUB, sawS2CResponse, sawS2CMessage, raw)
	}

	_ = client.Close()
	_ = proxy.Close()
}

// TestAuditSinkConcurrent ensures the mutex-protected sink is race-free when
// many pumps log simultaneously.
func TestAuditSinkConcurrent(t *testing.T) {
	sink, buf := newBufferSink()
	var wg sync.WaitGroup
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < 200; i++ {
				sink.log(event{Kind: "frame", Direction: "s2c", Offset: int64(g*1000 + i)})
			}
		}(g)
	}
	wg.Wait()
	if lines := bytes.Count(buf.Bytes(), []byte{'\n'}); lines != 1600 {
		t.Fatalf("audit lines = %d, want 1600", lines)
	}
}
