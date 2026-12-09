package main

import (
	"flag"
	"fmt"
	"os"
	"runtime"
	"time"

	"prescreen.local/ps-cc6a3daa3c/spicestream"
)

type cyclicReader struct {
	frame []byte
	pos   int
}

func (r *cyclicReader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	written := 0
	for written < len(p) {
		chunk := r.frame[r.pos:]
		n := copy(p[written:], chunk)
		written += n
		r.pos += n
		if r.pos == len(r.frame) {
			r.pos = 0
		}
		if n == 0 {
			break
		}
	}
	return written, nil
}

func channelByName(name string) spicestream.ChannelType {
	switch name {
	case "main":
		return spicestream.ChannelMain
	case "display":
		return spicestream.ChannelDisplay
	case "inputs":
		return spicestream.ChannelInputs
	case "cursor":
		return spicestream.ChannelCursor
	case "playback":
		return spicestream.ChannelPlayback
	case "record":
		return spicestream.ChannelRecord
	case "tunnel":
		return spicestream.ChannelTunnel
	case "smartcard":
		return spicestream.ChannelSmartcard
	case "usbredir":
		return spicestream.ChannelUSBRedir
	case "port":
		return spicestream.ChannelPort
	case "webdav":
		return spicestream.ChannelWebDAV
	case "none", "":
		return spicestream.ChannelUnspecified
	default:
		return spicestream.ChannelUnspecified
	}
}

func main() {
	frameCount := flag.Int("frames", 350_000, "number of frames to decode")
	payloadSize := flag.Int("payload", 32, "payload bytes per frame")
	format := flag.String("format", "mini", "header format: mini or full")
	channel := flag.String("channel", "display", "SPICE channel name or none")
	direction := flag.String("direction", "server", "direction: server, client, or both")
	minFPS := flag.Float64("min-fps", 350_000, "minimum required frames per second")
	flag.Parse()

	if *frameCount <= 0 || *payloadSize < 0 || *payloadSize > int(spicestream.HardMaxBodySize) {
		fmt.Fprintln(os.Stderr, "invalid frames or payload size")
		os.Exit(2)
	}
	runtime.GOMAXPROCS(1)

	payload := make([]byte, *payloadSize)
	var frame []byte
	switch *format {
	case "mini":
		frame = spicestream.AppendMiniHeader(nil, spicestream.MessageFirstChannelSpecific, uint32(*payloadSize))
		frame = append(frame, payload...)
	case "full":
		frame = spicestream.AppendFullHeader(nil, 1, spicestream.MessageFirstChannelSpecific,
			uint32(*payloadSize), 0)
		frame = append(frame, payload...)
	default:
		fmt.Fprintf(os.Stderr, "unsupported format %q\n", *format)
		os.Exit(2)
	}

	var directionValue spicestream.Direction
	switch *direction {
	case "server":
		directionValue = spicestream.DirectionServerToClient
	case "client":
		directionValue = spicestream.DirectionClientToServer
	case "both":
		directionValue = spicestream.DirectionBoth
	default:
		fmt.Fprintf(os.Stderr, "unsupported direction %q\n", *direction)
		os.Exit(2)
	}

	options := []spicestream.Option{
		spicestream.WithChannel(channelByName(*channel), directionValue),
	}
	var reader *spicestream.Reader
	if *format == "mini" {
		reader = spicestream.NewMiniReader(&cyclicReader{frame: frame}, options...)
	} else {
		reader = spicestream.NewFullReader(&cyclicReader{frame: frame}, options...)
	}

	start := time.Now()
	for i := 0; i < *frameCount; i++ {
		decoded, err := reader.ReadFrame()
		if err != nil {
			fmt.Fprintf(os.Stderr, "frame %d: %v\n", i, err)
			os.Exit(1)
		}
		if len(decoded.Body) != *payloadSize {
			fmt.Fprintf(os.Stderr, "frame %d has body length %d\n", i, len(decoded.Body))
			os.Exit(1)
		}
	}
	elapsed := time.Since(start)
	fps := float64(*frameCount) / elapsed.Seconds()
	fmt.Printf("format=%s channel=%s frames=%d payload=%d bytes elapsed=%s fps=%.0f GOMAXPROCS=%d\n",
		*format, *channel, *frameCount, *payloadSize, elapsed, fps, runtime.GOMAXPROCS(0))
	if fps < *minFPS {
		fmt.Fprintf(os.Stderr, "throughput %.0f fps is below required %.0f fps\n", fps, *minFPS)
		os.Exit(1)
	}
}
