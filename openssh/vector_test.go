package openssh

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha1"
	"crypto/sha256"
	"crypto/sha512"
	"encoding/binary"
	"math/big"
)

type testKeys struct {
	edPub     ed25519.PublicKey
	edPriv    ed25519.PrivateKey
	rsaPriv   *rsa.PrivateKey
	ecPriv    *ecdsa.PrivateKey
	caEdPub   ed25519.PublicKey
	caEdPriv  ed25519.PrivateKey
	caRsaPriv *rsa.PrivateKey
	caEcPriv  *ecdsa.PrivateKey
}

func ellipticP256() elliptic.Curve { return elliptic.P256() }

func ellipticMarshal(pub *ecdsa.PublicKey) []byte {
	return elliptic.Marshal(pub.Curve, pub.X, pub.Y)
}

func sha1Sum(message []byte) [20]byte { return sha1.Sum(message) }

func generateTestKeys() *testKeys {
	edPub, edPriv, err := ed25519.GenerateKey(rand.Reader)
	mustOK(err)
	caEdPub, caEdPriv, err := ed25519.GenerateKey(rand.Reader)
	mustOK(err)
	rsaPriv, err := rsa.GenerateKey(rand.Reader, 2048)
	mustOK(err)
	caRsaPriv, err := rsa.GenerateKey(rand.Reader, 2048)
	mustOK(err)
	ecPriv, err := ecdsa.GenerateKey(ellipticP256(), rand.Reader)
	mustOK(err)
	caEcPriv, err := ecdsa.GenerateKey(ellipticP256(), rand.Reader)
	mustOK(err)
	return &testKeys{
		edPub: edPub, edPriv: edPriv,
		caEdPub: caEdPub, caEdPriv: caEdPriv,
		rsaPriv: rsaPriv, caRsaPriv: caRsaPriv,
		ecPriv: ecPriv, caEcPriv: caEcPriv,
	}
}

func mustOK(err error) {
	if err != nil {
		panic(err)
	}
}

func putU32(b []byte, v uint32) { binary.BigEndian.PutUint32(b, v) }

func strBytes(s []byte) []byte {
	out := make([]byte, 4+len(s))
	binary.BigEndian.PutUint32(out, uint32(len(s)))
	copy(out[4:], s)
	return out
}

func strStr(s string) []byte { return strBytes([]byte(s)) }

func mpintBytes(v *big.Int) []byte {
	if v.Sign() == 0 {
		return strBytes(nil)
	}
	raw := v.Bytes()
	if raw[0]&0x80 != 0 {
		raw = append([]byte{0x00}, raw...)
	}
	return strBytes(raw)
}

func ed25519Wire(pub ed25519.PublicKey) []byte {
	var b builder
	b.str(KeyEd25519)
	b.bytes(pub)
	return b.buf
}

// certEd25519Key emits the type-less ed25519 key payload wrapped in the
// certificate's length-prefixed key string.
func certEd25519Key(pub ed25519.PublicKey) []byte {
	return strBytes(pub)
}

func rsaWire(pub *rsa.PublicKey) []byte {
	var b builder
	b.str(KeyRSA)
	b.mpint(big.NewInt(int64(pub.E)))
	b.mpint(pub.N)
	return b.buf
}

func ecdsaWire(pub *ecdsa.PublicKey) []byte {
	var b builder
	name := "ecdsa-sha2-nistp256"
	b.str(name)
	b.str("nistp256")
	b.bytes(ellipticMarshal(pub))
	return b.buf
}

// signBlob builds an SSH signature blob with the given type name.
func signBlob(sigType string, sig []byte) []byte {
	var b builder
	b.str(sigType)
	b.bytes(sig)
	return b.buf
}

func signEd25519(priv ed25519.PrivateKey, message []byte) []byte {
	sig := ed25519.Sign(priv, message)
	return signBlob(KeyEd25519, sig)
}

func signRSA(priv *rsa.PrivateKey, sigType string, message []byte) []byte {
	var h crypto.Hash
	switch sigType {
	case KeyRSA:
		h = crypto.SHA1
	case "rsa-sha2-256":
		h = crypto.SHA256
	case "rsa-sha2-512":
		h = crypto.SHA512
	}
	digest := hashSum(h, message)
	sig, err := rsa.SignPKCS1v15(rand.Reader, priv, h, digest)
	mustOK(err)
	return signBlob(sigType, sig)
}

func signECDSA(priv *ecdsa.PrivateKey, message []byte) []byte {
	digest := sha256.Sum256(message)
	r, s, err := ecdsa.Sign(rand.Reader, priv, digest[:])
	mustOK(err)
	var inner builder
	inner.mpint(r)
	inner.mpint(s)
	return signBlob("ecdsa-sha2-nistp256", inner.buf)
}

func hashSum(h crypto.Hash, message []byte) []byte {
	switch h {
	case crypto.SHA1:
		s := sha1Sum(message)
		return s[:]
	case crypto.SHA256:
		s := sha256.Sum256(message)
		return s[:]
	case crypto.SHA512:
		s := sha512.Sum512(message)
		return s[:]
	}
	panic("unsupported hash")
}

// buildCertificate assembles a valid ed25519 certificate wire blob signed by
// caPriv. critical/extensions are emitted in the given order so tests can also
// produce deliberately unsorted variants.
func buildCertificate(pub ed25519.PublicKey, caPriv ed25519.PrivateKey,
	critical, extensions [][2]string, serial uint64, certType uint32) []byte {

	var cert builder
	cert.str("ssh-ed25519-cert-v01@openssh.com")
	nonce := make([]byte, 32)
	_, _ = rand.Read(nonce)
	cert.bytes(nonce)
	cert.raw(certEd25519Key(pub))
	cert.u64(serial)
	cert.u32(certType)
	cert.str("test-key")

	var principals builder
	principals.str("alice")
	principals.str("admin")
	cert.bytes(principals.buf)

	cert.u64(0)
	cert.u64(0)

	var crit builder
	for _, kv := range critical {
		crit.str(kv[0])
		var val builder
		val.str(kv[1])
		crit.bytes(val.buf)
	}
	cert.bytes(crit.buf)

	var ext builder
	for _, kv := range extensions {
		ext.str(kv[0])
		ext.str(kv[1])
	}
	cert.bytes(ext.buf)

	cert.bytes(nil) // reserved

	caPub := caPriv.Public().(ed25519.PublicKey)
	cert.bytes(ed25519Wire(caPub))

	// The signature covers every field including the CA key, excluding only
	// the trailing signature string itself.
	signedMessage := bytesClone(cert.buf)
	sig := signEd25519(caPriv, signedMessage)
	cert.bytes(sig)
	return cert.buf
}

// buildPrivateKey builds an unencrypted openssh-key-v1 container for an
// ed25519 key, including checkints and incremental padding.
func buildPrivateKey(priv ed25519.PrivateKey, comment string) []byte {
	seed := priv.Seed()
	pub := priv.Public().(ed25519.PublicKey)

	var privSection builder
	check := make([]byte, 4)
	_, _ = rand.Read(check)
	privSection.raw(check)
	privSection.raw(check)
	privSection.str(KeyEd25519)
	privSection.bytes(pub)
	privSection.bytes(append(append([]byte(nil), seed...), pub...))
	privSection.str(comment)

	padLen := noneBlockSize - len(privSection.buf)%noneBlockSize
	for i := 1; i <= padLen; i++ {
		privSection.buf = append(privSection.buf, byte(i))
	}

	var out builder
	out.raw([]byte(authMagic))
	out.str(cipherNone)
	out.str(kdfNone)
	out.bytes(nil) // kdf options
	out.u32(1)
	out.raw(strBytes(ed25519Wire(pub)))
	out.raw(strBytes(privSection.buf))
	return out.buf
}
