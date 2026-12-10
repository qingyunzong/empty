package openssh

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/sha256"
	"crypto/sha512"
	"hash"
)

// Well known SSH type name constants.
const (
	KeyEd25519   = "ssh-ed25519"
	KeyRSA       = "ssh-rsa"
	KeySKEd25519 = "sk-ssh-ed25519@openssh.com"

	// Certificate types carried in the cert-type uint32 field.
	CertUser = 1
	CertHost = 2

	// Defensive upper bounds for attacker-controlled multi-precision
	// integers. 16384-bit moduli cover every realistic RSA deployment while
	// blocking pathological allocations from malformed length prefixes.
	maxRSABits      = 16384
	maxExponentBits = 64
)

func ecdsaName(curve string) string {
	switch curve {
	case "nistp256", "nistp384", "nistp521":
		return "ecdsa-sha2-" + curve
	}
	return ""
}

func skECDSAName(curve string) string {
	name := ecdsaName(curve)
	if name == "" {
		return ""
	}
	return "sk-" + name + "@openssh.com"
}

// certKeyType maps a certificate type name to the inner public-key type name.
func certKeyType(certType string) (string, bool) {
	switch certType {
	case "ssh-ed25519-cert-v01@openssh.com":
		return KeyEd25519, true
	case "ssh-rsa-cert-v01@openssh.com":
		return KeyRSA, true
	case "sk-ssh-ed25519-cert-v01@openssh.com":
		return KeySKEd25519, true
	case "ecdsa-sha2-nistp256-cert-v01@openssh.com":
		return ecdsaName("nistp256"), true
	case "ecdsa-sha2-nistp384-cert-v01@openssh.com":
		return ecdsaName("nistp384"), true
	case "ecdsa-sha2-nistp521-cert-v01@openssh.com":
		return ecdsaName("nistp521"), true
	case "sk-ecdsa-sha2-nistp256-cert-v01@openssh.com":
		return skECDSAName("nistp256"), true
	}
	return "", false
}

// PublicKey is a parsed SSH public key in one of the supported formats.
type PublicKey interface {
	// Type returns the SSH wire type name, e.g. "ssh-ed25519".
	Type() string
	// Marshal re-emits the canonical SSH wire encoding.
	Marshal() []byte
	// Verify checks sig over message using the rules of this key type.
	Verify(message []byte, sig *Signature) error
}

// Signature is an SSH signature blob: a type name followed by type-specific
// signature octets.
type Signature struct {
	Type string
	Blob []byte
	raw  []byte
}

// ParseSignature parses an SSH signature wire blob and rejects trailing bytes.
func ParseSignature(data []byte) (*Signature, error) {
	r := newReader(data)
	return parseSignatureReader(r)
}

func parseSignatureReader(r *reader) (*Signature, error) {
	sig := &Signature{
		Type: string(r.string()),
		raw:  r.buf,
	}
	sig.Blob = r.copyString()
	r.requireEmpty()
	if r.failed() {
		return nil, r.err
	}
	if sig.Type == "" {
		return nil, ErrBadSignature
	}
	return sig, nil
}

// Marshal re-emits the signature in its canonical wire form.
func (s *Signature) Marshal() []byte {
	if len(s.raw) != 0 {
		return append([]byte(nil), s.raw...)
	}
	var b builder
	b.str(s.Type)
	b.bytes(s.Blob)
	return b.buf
}

// parseECDSAPoint decodes an uncompressed SEC1 point and requires it to lie
// on the named NIST curve.
func parseECDSAPoint(curveName string, point []byte) (*ecdsa.PublicKey, error) {
	var c elliptic.Curve
	switch curveName {
	case "nistp256":
		c = elliptic.P256()
	case "nistp384":
		c = elliptic.P384()
	case "nistp521":
		c = elliptic.P521()
	default:
		return nil, ErrUnknownKeyType
	}
	x, y := elliptic.Unmarshal(c, point)
	if x == nil {
		return nil, ErrBadLength
	}
	return &ecdsa.PublicKey{Curve: c, X: x, Y: y}, nil
}

func curveHash(c elliptic.Curve) (func() hash.Hash, crypto.Hash) {
	switch c {
	case elliptic.P256():
		return sha256.New, crypto.SHA256
	case elliptic.P384():
		return sha512.New384, crypto.SHA384
	case elliptic.P521():
		return sha512.New512_256, crypto.SHA512
	}
	return nil, 0
}
