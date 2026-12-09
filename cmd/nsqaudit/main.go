// Command nsqaudit is a reference audit tool and transparent TCP auditing
// proxy built on package nsqcodec.
//
//	nsqaudit decode [-mode client|server] [-max-frame bytes] [file]
//	nsqaudit proxy  -listen addr -upstream addr [-audit file]
//
// decode reads a raw NSQ byte stream from a file or stdin and emits one
// JSON audit record per decoded protocol unit; stats and throughput go to
// stderr. proxy accepts TCP connections, forwards every byte to an upstream
// nsqd (or another NSQ endpoint) and decodes both directions for the audit
// log without altering the forwarded traffic.
package main

import (
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"os/signal"
	"sync"
	"syscall"
	"time"

	"prescreen.local/ps-0d9bed342c/nsqcodec"
)

func main() {
	if len(os.Args) < 2 {
		usage()
		os.Exit(2)
	}
	var code int
	switch os.Args[1] {
	case "decode":
		code = runDecode(os.Args[2:])
	case "proxy":
		code = runProxy(os.Args[2:])
	case "-h", "--help", "help":
		usage()
	default:
		fmt.Fprintf(os.Stderr, "nsqaudit: unknown subcommand %q\n\n", os.Args[1])
		usage()
		code = 2
	}
	os.Exit(code)
}

func usage() {
	fmt.Fprintln(os.Stderr, "usage: nsqaudit <decode|proxy> [flags]")
	fmt.Fprintln(os.Stderr, "\n  decode [-mode client|server] [-max-frame N] [-file path]")
	fmt.Fprintln(os.Stderr, "         Decode a raw NSQ stream (file or stdin) as JSONL.")
	fmt.Fprintln(os.Stderr, "  proxy  -listen addr -upstream addr [-audit path]")
	fmt.Fprintln(os.Stderr, "         Run a transparent TCP audit proxy.")
}

// event is the JSON audit record emitted by the CLI and proxy.
type event struct {
	Time            time.Time `json:"time"`
	Direction       string    `json:"direction,omitempty"`
	Kind            string    `json:"kind"`
	Offset          int64     `json:"offset"`
	Command         string    `json:"command,omitempty"`
	Line            string    `json:"line,omitempty"`
	Args            []string  `json:"args,omitempty"`
	Topic           string    `json:"topic,omitempty"`
	RDY             int64     `json:"rdy,omitempty"`
	TimeoutMS       int64     `json:"timeout_ms,omitempty"`
	MessageID       string    `json:"message_id,omitempty"`
	RawID           string    `json:"raw_id,omitempty"`
	MPUBCount       int       `json:"mpub_count,omitempty"`
	MPUBSizes       []int     `json:"mpub_sizes,omitempty"`
	MPUBHashes      []string  `json:"mpub_sha256,omitempty"`
	MPUBMessagesB64 []string  `json:"mpub_messages_b64,omitempty"`
	BodyLen         int       `json:"body_len,omitempty"`
	BodyB64         string    `json:"body_b64,omitempty"`
	BodySHA256      string    `json:"body_sha256,omitempty"`
	FrameType       string    `json:"frame_type,omitempty"`
	FrameCode       uint32    `json:"frame_code,omitempty"`
	TimestampNS     int64     `json:"timestamp_ns,omitempty"`
	Attempts        uint16    `json:"attempts,omitempty"`
	WireMessageID   string    `json:"wire_message_id,omitempty"`
	MessageLen      int       `json:"message_len,omitempty"`
	MessageB64      string    `json:"message_b64,omitempty"`
	MessageSHA256   string    `json:"message_sha256,omitempty"`
	Error           string    `json:"error,omitempty"`
}

func sha256Hex(b []byte) string {
	if len(b) == 0 {
		return ""
	}
	sum := sha256.Sum256(b)
	return hex.EncodeToString(sum[:])
}

func toEvent(rec *nsqcodec.Record, direction string, includeBodies bool) event {
	ev := event{
		Time:      time.Now().UTC(),
		Direction: direction,
		Kind:      rec.Kind.String(),
		Offset:    rec.Offset,
		Error:     errText(rec.Err),
	}
	switch rec.Kind {
	case nsqcodec.KindMagic:
		ev.Line = string(rec.Magic)
	case nsqcodec.KindCommand:
		ev.Command = rec.Command
		ev.Line = string(rec.Line)
		ev.Topic = string(rec.Topic)
		ev.RDY = rec.RDY
		ev.TimeoutMS = rec.Timeout
		if len(rec.RawID) > 0 {
			ev.MessageID = rec.ID.String()
		}
		ev.RawID = string(rec.RawID)
		if len(rec.Args) > 0 {
			ev.Args = make([]string, len(rec.Args))
			for i, arg := range rec.Args {
				ev.Args[i] = string(arg)
			}
		}
		if rec.MPUB != nil {
			messages, err := rec.MPUB.Messages()
			if err != nil {
				ev.Error = joinErrors(ev.Error, err.Error())
			}
			ev.MPUBCount = int(rec.MPUB.Count)
			ev.MPUBSizes = make([]int, len(messages))
			ev.MPUBHashes = make([]string, len(messages))
			if includeBodies {
				ev.MPUBMessagesB64 = make([]string, len(messages))
			}
			for i, msg := range messages {
				ev.MPUBSizes[i] = len(msg)
				ev.MPUBHashes[i] = sha256Hex(msg)
				if includeBodies {
					ev.MPUBMessagesB64[i] = base64.StdEncoding.EncodeToString(msg)
				}
			}
		} else if len(rec.Body) > 0 {
			ev.BodyLen = len(rec.Body)
			ev.BodySHA256 = sha256Hex(rec.Body)
			if includeBodies {
				ev.BodyB64 = base64.StdEncoding.EncodeToString(rec.Body)
			}
		}
	case nsqcodec.KindFrame:
		ev.FrameType = rec.FrameType.String()
		ev.FrameCode = uint32(rec.FrameType)
		if rec.FrameType == nsqcodec.FrameMessage {
			ev.TimestampNS = rec.Timestamp
			ev.Attempts = rec.Attempts
			ev.WireMessageID = rec.MessageID.String()
			ev.MessageLen = len(rec.MessageBody)
			ev.MessageSHA256 = sha256Hex(rec.MessageBody)
			if includeBodies {
				ev.MessageB64 = base64.StdEncoding.EncodeToString(rec.MessageBody)
			}
		} else {
			// Response/error payloads are text.
			ev.Line = string(rec.FrameData)
			if len(rec.FrameData) > 0 {
				ev.BodyLen = len(rec.FrameData)
				ev.BodySHA256 = sha256Hex(rec.FrameData)
			}
		}
	}
	return ev
}

func errText(err error) string {
	if err == nil {
		return ""
	}
	return err.Error()
}

func joinErrors(a, b string) string {
	if a == "" {
		return b
	}
	return a + "; " + b
}

// isFatalDecodeError reports whether err terminates the stream. Semantic
// per-record violations leave the decoder aligned and are non-fatal.
func isFatalDecodeError(err error) bool {
	if err == nil {
		return false
	}
	nonFatal := []error{
		nsqcodec.ErrMPUBBounds,
		nsqcodec.ErrMPUBCount,
		nsqcodec.ErrMessageLayout,
		nsqcodec.ErrBadMessageID,
		nsqcodec.ErrUnknownFrameType,
		nsqcodec.ErrEmptyLine,
	}
	for _, sentinel := range nonFatal {
		if errors.Is(err, sentinel) {
			return false
		}
	}
	return true
}

type countingReader struct {
	r io.Reader
	n int64
}

func (c *countingReader) Read(p []byte) (int, error) {
	n, err := c.r.Read(p)
	c.n += int64(n)
	return n, err
}

func runDecode(args []string) int {
	fs := flag.NewFlagSet("decode", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	mode := fs.String("mode", "client", "stream direction: client (magic+commands) or server (frames)")
	maxFrame := fs.Int("max-frame", nsqcodec.DefaultMaxFrameSize, "maximum accepted frame/body size in bytes")
	file := fs.String("file", "", "input file (default: stdin)")
	includeBodies := fs.Bool("bodies", true, "include base64 payloads in JSON output")
	if err := fs.Parse(args); err != nil {
		return 2
	}
	if *file == "" && fs.NArg() > 0 {
		*file = fs.Arg(0)
	}

	var input io.Reader = os.Stdin
	var closer io.Closer
	if *file != "" {
		f, err := os.Open(*file)
		if err != nil {
			fmt.Fprintf(os.Stderr, "nsqaudit: open %s: %v\n", *file, err)
			return 1
		}
		input = f
		closer = f
	}
	cr := &countingReader{r: input}

	cfg := nsqcodec.Config{MaxFrameSize: *maxFrame}
	switch *mode {
	case "client", "c2s", "commands":
		cfg.Mode = nsqcodec.ModeClient
	case "server", "s2c", "frames":
		cfg.Mode = nsqcodec.ModeServer
	default:
		fmt.Fprintf(os.Stderr, "nsqaudit: invalid -mode %q (want client|server)\n", *mode)
		if closer != nil {
			closer.Close()
		}
		return 2
	}

	encoder := json.NewEncoder(os.Stdout)
	encoder.SetEscapeHTML(false)
	dec := nsqcodec.NewDecoder(cr, cfg)

	start := time.Now()
	records := 0
	validationErrors := 0
	fatalMessage := ""
	for {
		rec, err := dec.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if rec != nil {
			records++
			if rec.Err != nil {
				validationErrors++
			}
			if encErr := encoder.Encode(toEvent(rec, "", *includeBodies)); encErr != nil {
				fmt.Fprintf(os.Stderr, "nsqaudit: write JSON: %v\n", encErr)
				if closer != nil {
					closer.Close()
				}
				return 1
			}
		}
		if err != nil && isFatalDecodeError(err) {
			fatalMessage = err.Error()
			fmt.Fprintf(os.Stderr, "nsqaudit: fatal decode error: %v\n", err)
			break
		}
	}
	if closer != nil {
		closer.Close()
	}

	elapsed := time.Since(start)
	mbps := float64(cr.n) / elapsed.Seconds() / 1e6
	fmt.Fprintf(os.Stderr, "nsqaudit: records=%d validation_errors=%d bytes=%d elapsed=%s throughput=%.1f MB/s\n",
		records, validationErrors, cr.n, elapsed.Round(time.Microsecond), mbps)
	if fatalMessage != "" {
		return 1
	}
	return 0
}

// auditSink serializes JSONL audit events from multiple pump goroutines.
type auditSink struct {
	mu  sync.Mutex
	enc *json.Encoder
	f   *os.File
}

func newAuditSink(path string) (*auditSink, error) {
	sink := &auditSink{enc: json.NewEncoder(os.Stderr)}
	if path != "" {
		f, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o644)
		if err != nil {
			return nil, err
		}
		sink.f = f
		sink.enc = json.NewEncoder(f)
		sink.enc.SetEscapeHTML(false)
	}
	sink.enc.SetEscapeHTML(false)
	return sink, nil
}

func (a *auditSink) log(ev event) {
	if a == nil {
		return
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	_ = a.enc.Encode(ev)
}

func (a *auditSink) close() {
	if a != nil && a.f != nil {
		_ = a.f.Close()
	}
}

// Proxy is a running transparent auditing proxy.
type Proxy struct {
	listenAddr   string
	upstreamAddr string
	audit        *auditSink
	ln           net.Listener
	dialUpstream func() (net.Conn, error)
}

// StartProxy listens on listenAddr and forwards connections to upstreamAddr.
func StartProxy(listenAddr, upstreamAddr string, audit *auditSink) (*Proxy, error) {
	ln, err := net.Listen("tcp", listenAddr)
	if err != nil {
		return nil, fmt.Errorf("listen %s: %w", listenAddr, err)
	}
	p := NewProxy(ln, upstreamAddr, audit)
	go p.acceptLoop()
	return p, nil
}

// NewProxy wraps an existing listener and uses the default TCP dialer for
// upstreamAddr. It is mainly useful for tests with in-memory listeners.
func NewProxy(ln net.Listener, upstreamAddr string, audit *auditSink) *Proxy {
	p := &Proxy{
		listenAddr:   ln.Addr().String(),
		upstreamAddr: upstreamAddr,
		audit:        audit,
		ln:           ln,
	}
	p.dialUpstream = func() (net.Conn, error) {
		return net.DialTimeout("tcp", upstreamAddr, 5*time.Second)
	}
	return p
}

// NewProxyWithDialer wraps ln and uses dial to establish upstream connections.
// It is intended for tests and alternative transports.
func NewProxyWithDialer(ln net.Listener, audit *auditSink, dial func() (net.Conn, error)) *Proxy {
	p := &Proxy{audit: audit, ln: ln, dialUpstream: dial}
	if ln.Addr() != nil {
		p.listenAddr = ln.Addr().String()
	}
	return p
}

// Addr returns the proxy's local listen address.
func (p *Proxy) Addr() net.Addr { return p.ln.Addr() }

// Close stops accepting and closes the listener. Active connections are
// closed by their pump teardown.
func (p *Proxy) Close() error { return p.ln.Close() }

func (p *Proxy) acceptLoop() {
	for {
		conn, err := p.ln.Accept()
		if err != nil {
			return
		}
		go p.handleConn(conn)
	}
}

func (p *Proxy) handleConn(client net.Conn) {
	upstream, err := p.dialUpstream()
	if err != nil {
		p.audit.log(event{Time: time.Now().UTC(), Kind: "proxy", Error: "dial upstream: " + err.Error()})
		_ = client.Close()
		return
	}

	var once sync.Once
	closeAll := func() {
		once.Do(func() {
			_ = client.Close()
			_ = upstream.Close()
		})
	}

	var wg sync.WaitGroup
	wg.Add(2)
	go p.pump(client, upstream, nsqcodec.ModeClient, "c2s", &wg, closeAll)
	go p.pump(upstream, client, nsqcodec.ModeServer, "s2c", &wg, closeAll)
	wg.Wait()
	closeAll()
}

// pump copies bytes src -> dst while decoding the src direction for audit.
// Decoding never mutates or blocks the forwarded byte stream.
func (p *Proxy) pump(src, dst net.Conn, mode nsqcodec.Mode, direction string, wg *sync.WaitGroup, closeAll func()) {
	defer wg.Done()
	defer closeAll()

	stream := nsqcodec.NewStream(nsqcodec.Config{Mode: mode})
	buf := make([]byte, 64<<10)
	for {
		n, err := src.Read(buf)
		if n > 0 {
			chunk := buf[:n]
			stream.Feed(chunk)
			p.drainStream(stream, direction)
			if _, writeErr := dst.Write(chunk); writeErr != nil {
				return
			}
		}
		if err != nil {
			return
		}
	}
}

func (p *Proxy) drainStream(stream *nsqcodec.Stream, direction string) {
	for {
		rec, err := stream.Decode()
		if errors.Is(err, nsqcodec.ErrNeedMore) {
			return
		}
		if rec != nil {
			p.audit.log(toEvent(rec, direction, true))
		}
		if err != nil && isFatalDecodeError(err) {
			p.audit.log(event{
				Time:      time.Now().UTC(),
				Direction: direction,
				Kind:      "fatal",
				Error:     err.Error(),
			})
			return
		}
	}
}

func runProxy(args []string) int {
	fs := flag.NewFlagSet("proxy", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	listen := fs.String("listen", "127.0.0.1:11415", "proxy listen address")
	upstream := fs.String("upstream", "127.0.0.1:4150", "upstream NSQ nsqd address")
	auditPath := fs.String("audit", "", "JSONL audit log path (default: stderr)")
	if err := fs.Parse(args); err != nil {
		return 2
	}

	sink, err := newAuditSink(*auditPath)
	if err != nil {
		fmt.Fprintf(os.Stderr, "nsqaudit: audit sink: %v\n", err)
		return 1
	}
	defer sink.close()

	proxy, err := StartProxy(*listen, *upstream, sink)
	if err != nil {
		fmt.Fprintf(os.Stderr, "nsqaudit: %v\n", err)
		return 1
	}
	defer proxy.Close()
	fmt.Fprintf(os.Stderr, "nsqaudit proxy: %s -> %s (audit=%s)\n", proxy.Addr(), *upstream, auditDescription(*auditPath))

	signals := make(chan os.Signal, 1)
	signal.Notify(signals, os.Interrupt, syscall.SIGTERM)
	<-signals
	fmt.Fprintln(os.Stderr, "nsqaudit: shutting down")
	return 0
}

func auditDescription(path string) string {
	if path == "" {
		return "stderr"
	}
	return path
}
