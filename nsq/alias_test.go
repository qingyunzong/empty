package nsq_test

import (
	"bytes"
	"errors"
	"io"
	"testing"

	nsq "prescreen.local/ps-0d9bed342c/nsq"
)

func TestAliasRoundTrip(t *testing.T) {
	id := nsq.MessageID{}
	copy(id[:], "0123456789abcdef")
	wire := nsq.AppendMagic(nil)
	wire = append(wire, nsq.EncodeFIN(id)...)
	wire = append(wire, nsq.EncodePUB("alias.topic", []byte("ok"))...)

	dec := nsq.NewCommandDecoder(bytes.NewReader(wire))
	var commands []string
	for {
		rec, err := dec.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		if rec.Kind == nsq.KindCommand {
			commands = append(commands, rec.Command)
			if rec.Command == nsq.CmdPUB && string(rec.Topic) != "alias.topic" {
				t.Fatalf("topic = %q", rec.Topic)
			}
			if rec.Command == nsq.CmdFIN && rec.ID.String() != "0123456789abcdef" {
				t.Fatalf("fin id = %q", rec.ID)
			}
		}
	}
	if len(commands) != 2 || commands[0] != nsq.CmdFIN || commands[1] != nsq.CmdPUB {
		t.Fatalf("commands = %v", commands)
	}

	records, err := nsq.DecodeAll(wire, nsq.Config{Mode: nsq.ModeClient})
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 3 { // magic + FIN + PUB
		t.Fatalf("DecodeAll records = %d", len(records))
	}
	if !nsq.IsFatalError(nsq.ErrFrameTooLarge) {
		t.Fatal("IsFatalError should classify ErrFrameTooLarge")
	}
}
