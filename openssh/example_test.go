package openssh_test

import (
	"fmt"

	"prescreen.local/ps-9278330a34/openssh"
)

func ExampleParseCertificate_rejectingMalformedInput() {
	var blob []byte

	// Empty input is rejected with an ordinary error instead of panicking.
	if _, err := openssh.ParseCertificate(blob); err != nil {
		fmt.Println("rejected:", err)
	}
	// Output: rejected: openssh: truncated wire data
}

func ExampleParsePrivateKeyPEM_rejectingMalformedInput() {
	var pemBytes []byte

	if _, err := openssh.ParsePrivateKeyPEM(pemBytes); err != nil {
		fmt.Println("rejected:", err)
	}
	// Output: rejected: openssh: expected OPENSSH PRIVATE KEY PEM block
}
