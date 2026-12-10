package openssh

import (
	"encoding/base64"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// TestSSHCrossValidation exercises keys and certificates produced by the
// real OpenSSH ssh-keygen binary. The test is skipped automatically when the
// fixture directory is absent (it is generated manually via testdata scripts).
func TestSSHCrossValidation(t *testing.T) {
	dir := os.Getenv("OPENSSH_CROSS_DIR")
	if dir == "" {
		t.Skip("OPENSSH_CROSS_DIR not set; skipping ssh-keygen cross validation")
	}

	for _, name := range []string{"ed_key", "rsa_key", "ec_key"} {
		pemBytes, err := os.ReadFile(filepath.Join(dir, name))
		if err != nil {
			t.Fatalf("read %s: %v", name, err)
		}
		pk, err := ParsePrivateKeyPEM(pemBytes)
		if err != nil {
			t.Fatalf("ParsePrivateKeyPEM(%s): %v", name, err)
		}
		if pk.PublicKey == nil || pk.Comment == "" {
			t.Fatalf("%s: missing parsed fields", name)
		}

		pubLine, err := os.ReadFile(filepath.Join(dir, name+".pub"))
		if err != nil {
			t.Fatalf("read %s.pub: %v", name, err)
		}
		pub, comment, err := ParseAuthorizedKey(pubLine)
		if err != nil {
			t.Fatalf("ParseAuthorizedKey(%s.pub): %v", name, err)
		}
		if pub.Type() != pk.PublicKey.Type() || comment != pk.Comment {
			t.Fatalf("%s: public/private type or comment mismatch", name)
		}
	}

	for _, name := range []string{"ed_key-cert.pub", "ec_key-cert.pub"} {
		line, err := os.ReadFile(filepath.Join(dir, name))
		if err != nil {
			t.Fatalf("read %s: %v", name, err)
		}
		fields := strings.Fields(string(line))
		if len(fields) < 2 {
			t.Fatalf("%s: malformed cert line", name)
		}
		blob, err := base64.StdEncoding.DecodeString(fields[1])
		if err != nil {
			t.Fatalf("decode %s: %v", name, err)
		}
		cert, err := ParseCertificate(blob)
		if err != nil {
			t.Fatalf("ParseCertificate(%s): %v", name, err)
		}
		if err := cert.Verify(); err != nil {
			t.Fatalf("Verify(%s): %v", name, err)
		}
		if name == "ed_key-cert.pub" && (!cert.IsUser() || len(cert.Principals) == 0) {
			t.Fatalf("%s: unexpected cert metadata", name)
		}
		if name == "ec_key-cert.pub" && !cert.IsHost() {
			t.Fatalf("%s: expected host certificate", name)
		}
	}
}
