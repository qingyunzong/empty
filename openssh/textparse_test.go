package openssh

import (
	"encoding/base64"
	"testing"
)

func TestAuthorizedKeyLine(t *testing.T) {
	k := generateTestKeys()
	encoded := base64.StdEncoding.EncodeToString(ed25519Wire(k.edPub))

	pub, comment, err := ParseAuthorizedKey([]byte(KeyEd25519 + " " + encoded + " user@host"))
	if err != nil {
		t.Fatalf("ParseAuthorizedKey: %v", err)
	}
	if pub.Type() != KeyEd25519 || comment != "user@host" {
		t.Fatal("authorized key fields mismatch")
	}

	if _, _, err := ParseAuthorizedKey([]byte("garbage line")); err == nil {
		t.Fatal("accepted malformed line")
	}
}

func TestKnownHostsCertificateLine(t *testing.T) {
	k := generateTestKeys()
	certWire := buildCertificate(k.edPub, k.caEdPriv, nil, nil, 1, CertHost)
	encoded := base64.StdEncoding.EncodeToString(certWire)

	_, cert, err := ParseKnownHostsLine([]byte(
		"@cert-authority *.example.com ssh-ed25519-cert-v01@openssh.com " + encoded))
	if err != nil {
		t.Fatalf("ParseKnownHostsLine: %v", err)
	}
	if cert.Type != "ssh-ed25519-cert-v01@openssh.com" || !cert.IsHost() {
		t.Fatal("certificate line fields mismatch")
	}

	pubEncoded := base64.StdEncoding.EncodeToString(ed25519Wire(k.edPub))
	pub, cert2, err := ParseKnownHostsLine([]byte("host.example.com " + KeyEd25519 + " " + pubEncoded))
	if err != nil {
		t.Fatalf("plain known_hosts line: %v", err)
	}
	if pub == nil || cert2 != nil || pub.Type() != KeyEd25519 {
		t.Fatal("plain known_hosts parse mismatch")
	}
}
