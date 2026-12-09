package coaptcp_test

import (
	"bufio"
	"bytes"
	"errors"
	"fmt"
	"log"

	coaptcp "prescreen.local/ps-fb6f290f79"
)

// A gateway connection typically reads framed messages from a net.Conn.
func ExampleFrameReader() {
	// In production this would be conn, where conn implements io.Reader.
	conn := bytes.NewReader(mustMarshalExample())

	reader := coaptcp.NewFrameReader(conn, coaptcp.DefaultMaxFrameSize)
	msg, frame, err := reader.ReadMessage()
	if err != nil {
		log.Fatalf("reject frame: %v", err)
	}
	fmt.Printf("frame=%d code=0x%02X payload=%q\n", frame.Length, byte(msg.Code), string(msg.Payload))
	// Output: frame=8 code=0x02 payload="hi"
}

// SplitFrame integrates with bufio.Scanner when the gateway already owns a
// scanning loop. It tolerates any byte segmentation.
func ExampleSplitFrame() {
	stream := bytes.NewReader(mustMarshalExample())
	scanner := bufio.NewScanner(stream)
	scanner.Split(coaptcp.SplitFrame(coaptcp.DefaultMaxFrameSize))
	scanner.Buffer(make([]byte, 128), coaptcp.MaxCoAPOverTCPLen+4)

	for scanner.Scan() {
		frame, err := coaptcp.ParseFrame(scanner.Bytes(), coaptcp.DefaultMaxFrameSize)
		if err != nil {
			log.Fatalf("bad frame: %v", err)
		}
		msg, err := frame.Parse()
		if err != nil {
			log.Fatalf("bad message: %v", err)
		}
		fmt.Println(msg.Code == coaptcp.CodePOST)
	}
	if err := scanner.Err(); err != nil {
		log.Fatalf("stream rejected: %v", err)
	}
	// Output: true
}

// BERT gateways validate the negotiated block size and payload alignment
// before touching the transfer buffer.
func ExampleValidateBERTTransfer() {
	block, err := coaptcp.ParseBlock([]byte{0x00, 0x02, 0x4F}) // NUM=2, M=1, SZX=7
	if err != nil {
		log.Fatal(err)
	}
	payload := make([]byte, 2*coaptcp.BERTMinBlockSize)
	if err := coaptcp.ValidateBERTTransfer(block, coaptcp.BERTMinBlockSize, payload); err != nil {
		log.Fatalf("BERT rejected: %v", err)
	}

	bad := coaptcp.Block{Number: 1, More: true, SZX: 7}
	err = coaptcp.ValidateBERTTransfer(bad, 2048, payload)
	fmt.Println(errors.Is(err, coaptcp.ErrInvalidBERT))
	// Output: true
}

func mustMarshalExample() []byte {
	msg := &coaptcp.Message{
		Code:    coaptcp.CodePOST,
		Token:   coaptcp.Token{0xAA},
		Options: coaptcp.Options{{Number: 11, Value: []byte("n")}},
		Payload: []byte("hi"),
	}
	wire, err := coaptcp.Marshal(msg)
	if err != nil {
		log.Fatal(err)
	}
	return wire
}
