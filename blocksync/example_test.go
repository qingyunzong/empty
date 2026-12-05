package blocksync_test

import (
	"bytes"
	"fmt"
	"log"

	"prescreen.local/ps-345cda8476/blocksync"
)

// This example shows the complete three-phase protocol: the receiver signs
// its baseline, the sender produces a delta for the new version, and the
// receiver reconstructs the new file from baseline + delta.
func Example() {
	baseline := []byte("repeating baseline content, block by block, across the file")
	updated := append([]byte("inserted-prefix:"), baseline...)

	// Phase 1 (receiver): build the baseline signature.
	sig, err := blocksync.BuildSignature(bytes.NewReader(baseline), int64(len(baseline)),
		blocksync.Options{BlockSize: 16})
	if err != nil {
		log.Fatal(err)
	}

	// The signature is serialized to the sender over the wire.
	var sigWire bytes.Buffer
	if _, err := sig.WriteTo(&sigWire); err != nil {
		log.Fatal(err)
	}
	remoteSig, err := blocksync.ReadSignature(&sigWire)
	if err != nil {
		log.Fatal(err)
	}

	// Phase 2 (sender): scan the new file and emit the compact delta.
	var delta bytes.Buffer
	if _, err := blocksync.GenerateDelta(bytes.NewReader(updated), remoteSig, &delta); err != nil {
		log.Fatal(err)
	}

	// Phase 3 (receiver): verify the baseline and reconstruct atomically.
	var rebuilt bytes.Buffer
	if err := blocksync.Patch(bytes.NewReader(delta.Bytes()),
		bytes.NewReader(baseline), int64(len(baseline)), &rebuilt); err != nil {
		log.Fatal(err)
	}

	fmt.Println(bytes.Equal(rebuilt.Bytes(), updated))
	// Output: true
}
