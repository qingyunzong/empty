package openssh

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/sha512"
	"math/big"
)

type ed25519PublicKey struct {
	name string
	key  ed25519.PublicKey
}

func (k *ed25519PublicKey) Type() string { return k.name }

func (k *ed25519PublicKey) Marshal() []byte {
	var b builder
	b.str(k.name)
	b.bytes(k.key)
	return b.buf
}

func (k *ed25519PublicKey) Verify(message []byte, sig *Signature) error {
	if sig.Type != KeyEd25519 {
		return ErrBadSignature
	}
	if len(sig.Blob) != ed25519.SignatureSize {
		return ErrBadSignature
	}
	if !ed25519.Verify(k.key, message, sig.Blob) {
		return ErrSignatureMismatch
	}
	return nil
}

type rsaPublicKey struct {
	key rsa.PublicKey
}

func (k *rsaPublicKey) Type() string { return KeyRSA }

func (k *rsaPublicKey) Marshal() []byte {
	var b builder
	b.str(KeyRSA)
	b.mpint(big.NewInt(int64(k.key.E)))
	b.mpint(k.key.N)
	return b.buf
}

func (k *rsaPublicKey) Verify(message []byte, sig *Signature) error {
	var algo crypto.Hash
	switch sig.Type {
	case KeyRSA:
		algo = crypto.SHA1
	case "rsa-sha2-256":
		algo = crypto.SHA256
	case "rsa-sha2-512":
		algo = crypto.SHA512
	default:
		return ErrBadSignature
	}
	sigBytes := sig.Blob
	if len(sigBytes) == 0 {
		return ErrBadSignature
	}
	if len(sigBytes) != k.key.Size() {
		return ErrBadSignature
	}
	h := algo.New()
	h.Write(message)
	if err := rsa.VerifyPKCS1v15(&k.key, algo, h.Sum(nil), sigBytes); err != nil {
		return ErrSignatureMismatch
	}
	return nil
}

type ecdsaPublicKey struct {
	name  string
	curve string
	key   *ecdsa.PublicKey
}

func (k *ecdsaPublicKey) Type() string { return k.name }

func (k *ecdsaPublicKey) Marshal() []byte {
	var b builder
	b.str(k.name)
	b.str(k.curve)
	b.bytes(elliptic.Marshal(k.key.Curve, k.key.X, k.key.Y))
	return b.buf
}

func (k *ecdsaPublicKey) Verify(message []byte, sig *Signature) error {
	if sig.Type != k.name {
		return ErrBadSignature
	}
	sr := newReader(sig.Blob)
	rVal := sr.mpint(true)
	sVal := sr.mpint(true)
	sr.requireEmpty()
	if sr.failed() || rVal == nil || sVal == nil {
		return ErrBadSignature
	}
	newHash, _ := curveHash(k.key.Curve)
	if newHash == nil {
		return ErrBadSignature
	}
	h := newHash()
	h.Write(message)
	if !ecdsa.Verify(k.key, h.Sum(nil), rVal, sVal) {
		return ErrSignatureMismatch
	}
	return nil
}

type skEd25519PublicKey struct {
	application string
	key         ed25519.PublicKey
}

func (k *skEd25519PublicKey) Type() string { return KeySKEd25519 }

func (k *skEd25519PublicKey) Marshal() []byte {
	var b builder
	b.str(KeySKEd25519)
	b.bytes(k.key)
	b.str(k.application)
	return b.buf
}

func (k *skEd25519PublicKey) Verify(message []byte, sig *Signature) error {
	if sig.Type != KeySKEd25519 {
		return ErrBadSignature
	}
	sk, err := parseSKSignature(sig.Blob)
	if err != nil {
		return err
	}
	appDigest := sha512.Sum512([]byte(k.application))
	challenge := sha256.Sum256(message)
	m := makeSKMessage(appDigest[:], sk, challenge[:])
	if !ed25519.Verify(k.key, m, sk.signature) {
		return ErrSignatureMismatch
	}
	return nil
}

type skECDSAPublicKey struct {
	name        string
	curve       string
	application string
	key         *ecdsa.PublicKey
}

func (k *skECDSAPublicKey) Type() string { return k.name }

func (k *skECDSAPublicKey) Marshal() []byte {
	var b builder
	b.str(k.name)
	b.str(k.curve)
	b.bytes(elliptic.Marshal(k.key.Curve, k.key.X, k.key.Y))
	b.str(k.application)
	return b.buf
}

func (k *skECDSAPublicKey) Verify(message []byte, sig *Signature) error {
	if sig.Type != k.name {
		return ErrBadSignature
	}
	sk, err := parseSKSignature(sig.Blob)
	if err != nil {
		return err
	}
	appDigest := sha256.Sum256([]byte(k.application))
	challenge := sha256.Sum256(message)
	m := makeSKMessage(appDigest[:], sk, challenge[:])
	sr := newReader(sk.signature)
	rVal := sr.mpint(true)
	sVal := sr.mpint(true)
	sr.requireEmpty()
	if sr.failed() || rVal == nil || sVal == nil {
		return ErrBadSignature
	}
	newHash, _ := curveHash(k.key.Curve)
	if newHash == nil {
		return ErrBadSignature
	}
	h := newHash()
	h.Write(m)
	if !ecdsa.Verify(k.key, h.Sum(nil), rVal, sVal) {
		return ErrSignatureMismatch
	}
	return nil
}

// skSignature is the inner hardware-token signature payload defined in
// PROTOCOL.u2f: flags || counter || reserved-string || signature-string.
type skSignature struct {
	flags     byte
	counter   [4]byte
	signature []byte
}

func parseSKSignature(b []byte) (*skSignature, error) {
	r := newReader(b)
	head := r.byteN(5)
	reserved := r.string()
	sig := r.copyString()
	r.requireEmpty()
	if r.failed() {
		return nil, ErrBadSignature
	}
	if len(reserved) != 0 {
		return nil, ErrBadSignature
	}
	out := &skSignature{flags: head[0], signature: sig}
	copy(out.counter[:], head[1:5])
	return out, nil
}

func makeSKMessage(appDigest []byte, sk *skSignature, challenge []byte) []byte {
	m := make([]byte, 0, len(appDigest)+5+len(challenge))
	m = append(m, appDigest...)
	m = append(m, sk.flags)
	m = append(m, sk.counter[:]...)
	m = append(m, challenge...)
	return m
}
