package openssh

import (
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rsa"
	"encoding/pem"
	"math/big"
)

const (
	authMagic     = "openssh-key-v1\x00"
	cipherNone    = "none"
	kdfNone       = "none"
	noneBlockSize = 8
)

// PrivateKey is a parsed unencrypted OpenSSH private-key container
// (openssh-key-v1). The Crypto field holds the standard-library key object
// where one exists (rsa/ecdsa/ed25519).
type PrivateKey struct {
	Type      string
	PublicKey PublicKey
	Comment   string
	Crypto    any
	raw       []byte
}

// ParsePrivateKeyPEM parses an "-----BEGIN OPENSSH PRIVATE KEY-----" PEM block.
func ParsePrivateKeyPEM(pemBytes []byte) (*PrivateKey, error) {
	block, _ := pem.Decode(pemBytes)
	if block == nil || block.Type != "OPENSSH PRIVATE KEY" {
		return nil, ErrBadPEM
	}
	return ParsePrivateKey(block.Bytes)
}

// ParsePrivateKey parses the binary openssh-key-v1 container. Only the
// unencrypted "none" cipher is accepted; encrypted containers are rejected
// before any sensitive handling.
func ParsePrivateKey(data []byte) (*PrivateKey, error) {
	r := newReader(data)
	magic := r.byteN(len(authMagic))
	if r.failed() {
		return nil, r.err
	}
	if string(magic) != authMagic {
		return nil, ErrBadPEM
	}

	cipher := string(r.string())
	kdf := string(r.string())
	kdfOptions := r.copyString()
	keys := r.u32()
	if r.failed() {
		return nil, r.err
	}
	if cipher != cipherNone || kdf != kdfNone {
		return nil, ErrEncryptedKey
	}
	if len(kdfOptions) != 0 {
		return nil, ErrBadCipher
	}
	if keys != 1 {
		return nil, ErrBadLength
	}

	pub, err := nestedReader(r)
	if err != nil {
		return nil, err
	}
	pubType := string(pub.string())
	if pub.failed() {
		return nil, pub.err
	}
	pubKey, err := parsePublicKeyBody(pub, pubType)
	pub.requireEmpty()
	if err != nil {
		return nil, err
	}
	if pub.failed() {
		return nil, pub.err
	}

	privBlob := r.copyString()
	r.requireEmpty()
	if r.failed() {
		return nil, r.err
	}
	if len(privBlob)%noneBlockSize != 0 {
		return nil, ErrBadPadding
	}

	pr := newReader(privBlob)
	check1 := pr.u32()
	check2 := pr.u32()
	if pr.failed() {
		return nil, pr.err
	}
	if check1 != check2 {
		return nil, ErrCheckintMismatch
	}

	privType := string(pr.string())
	if pr.failed() {
		return nil, pr.err
	}
	if privType != pubType {
		return nil, ErrKeyTypeMismatch
	}

	pk, err := parsePrivateBody(pr, privType, pubKey)
	if err != nil {
		return nil, err
	}

	pk.Comment = string(pr.string())
	if pr.failed() {
		return nil, pr.err
	}

	// The remaining bytes are the strictly incremental alignment padding.
	paddingStart := pr.pos
	pad := pr.byteN(len(privBlob) - paddingStart)
	pr.requireEmpty()
	if pr.failed() {
		return nil, pr.err
	}
	if err := verifyPadding(pad); err != nil {
		return nil, err
	}

	pk.raw = data
	pk.PublicKey = pubKey
	return pk, nil
}

// Marshal re-emits the canonical wire bytes of the parsed container.
func (p *PrivateKey) Marshal() []byte {
	return append([]byte(nil), p.raw...)
}

// verifyPadding enforces OpenSSH's padding rule: octets are 1,2,3,...,block
// and the padding makes the private section a multiple of the block size.
func verifyPadding(pad []byte) error {
	if len(pad) == 0 || len(pad) > noneBlockSize {
		return ErrBadPadding
	}
	for i, b := range pad {
		if int(b) != i+1 {
			return ErrBadPadding
		}
	}
	return nil
}

func parsePrivateBody(r *reader, typ string, pub PublicKey) (*PrivateKey, error) {
	pk := &PrivateKey{Type: typ}
	switch typ {
	case KeyEd25519:
		embeddedPub := r.string()
		privString := r.string()
		if r.failed() {
			return nil, r.err
		}
		if len(embeddedPub) != ed25519.PublicKeySize || len(privString) != ed25519.PrivateKeySize {
			return nil, ErrBadLength
		}
		// OpenSSH stores the 64-byte ed25519 private representation:
		// seed (32) || public key (32). The seed is the first half.
		seed := privString[:ed25519.SeedSize]
		embeddedTail := privString[ed25519.SeedSize:]
		if !equalBytes(embeddedTail, embeddedPub) {
			return nil, ErrKeyTypeMismatch
		}
		derived := ed25519.NewKeyFromSeed(seed)
		if !equalBytes(derived.Public().(ed25519.PublicKey), embeddedPub) {
			return nil, ErrKeyTypeMismatch
		}
		outer, ok := pub.(*ed25519PublicKey)
		if !ok || !equalBytes(outer.key, embeddedPub) {
			return nil, ErrKeyTypeMismatch
		}
		pk.Crypto = derived

	case KeyRSA:
		n := r.mpint(true)
		e := r.mpint(true)
		d := r.mpint(true)
		iqmp := r.mpint(true)
		p := r.mpint(true)
		q := r.mpint(true)
		if r.failed() {
			return nil, r.err
		}
		if err := validateRSAPrivate(n, e, d, iqmp, p, q, pub); err != nil {
			return nil, err
		}
		phi := new(big.Int).Mul(new(big.Int).Sub(p, big.NewInt(1)),
			new(big.Int).Sub(q, big.NewInt(1)))
		dCheck := new(big.Int).Mod(d, phi)
		if dCheck.Sign() <= 0 {
			return nil, ErrNegativeMPInt
		}
		qinv := new(big.Int).ModInverse(q, p)
		if qinv == nil {
			return nil, ErrKeyTypeMismatch
		}
		pk.Crypto = &rsa.PrivateKey{
			PublicKey: rsa.PublicKey{N: n, E: int(e.Int64())},
			D:         d,
			Primes:    []*big.Int{p, q},
			Precomputed: rsa.PrecomputedValues{
				Dp:   new(big.Int).Mod(d, new(big.Int).Sub(p, big.NewInt(1))),
				Dq:   new(big.Int).Mod(d, new(big.Int).Sub(q, big.NewInt(1))),
				Qinv: qinv,
			},
		}

	case ecdsaName("nistp256"), ecdsaName("nistp384"), ecdsaName("nistp521"):
		curve := string(r.string())
		embeddedPoint := r.string()
		privMP := r.mpint(true)
		if r.failed() {
			return nil, r.err
		}
		if ecdsaName(curve) != typ || privMP == nil || privMP.Sign() <= 0 {
			return nil, ErrKeyTypeMismatch
		}
		pubKey, ok := pub.(*ecdsaPublicKey)
		if !ok || pubKey.curve != curve {
			return nil, ErrKeyTypeMismatch
		}
		ex, ey := elliptic.Unmarshal(pubKey.key.Curve, embeddedPoint)
		if ex == nil || ex.Cmp(pubKey.key.X) != 0 || ey.Cmp(pubKey.key.Y) != 0 {
			return nil, ErrKeyTypeMismatch
		}
		scalar := privMP.Bytes()
		size := (pubKey.key.Curve.Params().N.BitLen() + 7) / 8
		if len(scalar) > size {
			return nil, ErrBadMPInt
		}
		x, y := pubKey.key.Curve.ScalarBaseMult(scalar)
		if x == nil || x.Cmp(pubKey.key.X) != 0 || y.Cmp(pubKey.key.Y) != 0 {
			return nil, ErrKeyTypeMismatch
		}
		pk.Crypto = &ecdsa.PrivateKey{
			PublicKey: *pubKey.key,
			D:         privMP,
		}

	case KeySKEd25519:
		embeddedPub := r.string()
		app := r.string()
		if r.failed() {
			return nil, r.err
		}
		outer, ok := pub.(*skEd25519PublicKey)
		if !ok || !equalBytes(outer.key, embeddedPub) || outer.application != string(app) {
			return nil, ErrKeyTypeMismatch
		}

	case skECDSAName("nistp256"), skECDSAName("nistp384"), skECDSAName("nistp521"):
		curve := string(r.string())
		embeddedPoint := r.string()
		privMP := r.mpint(true)
		app := r.string()
		if r.failed() {
			return nil, r.err
		}
		outer, ok := pub.(*skECDSAPublicKey)
		if !ok || outer.curve != curve || outer.application != string(app) ||
			privMP == nil || privMP.Sign() <= 0 {
			return nil, ErrKeyTypeMismatch
		}
		ex, ey := elliptic.Unmarshal(outer.key.Curve, embeddedPoint)
		if ex == nil || ex.Cmp(outer.key.X) != 0 || ey.Cmp(outer.key.Y) != 0 {
			return nil, ErrKeyTypeMismatch
		}
		scalar := privMP.Bytes()
		size := (outer.key.Curve.Params().N.BitLen() + 7) / 8
		if len(scalar) > size {
			return nil, ErrBadMPInt
		}
		x, y := outer.key.Curve.ScalarBaseMult(scalar)
		if x == nil || x.Cmp(outer.key.X) != 0 || y.Cmp(outer.key.Y) != 0 {
			return nil, ErrKeyTypeMismatch
		}

	default:
		return nil, ErrUnknownKeyType
	}

	return pk, nil
}

func validateRSAPrivate(n, e, d, iqmp, p, q *big.Int, pub PublicKey) error {
	for _, v := range []*big.Int{n, e, d, iqmp, p, q} {
		if v == nil || v.Sign() <= 0 {
			return ErrNegativeMPInt
		}
	}
	if n.BitLen() > maxRSABits || d.BitLen() > maxRSABits ||
		p.BitLen() > maxRSABits || q.BitLen() > maxRSABits ||
		e.BitLen() > maxExponentBits {
		return ErrBadLength
	}
	if !e.IsInt64() || e.Int64() < 2 {
		return ErrNegativeMPInt
	}
	if new(big.Int).Mul(p, q).Cmp(n) != 0 {
		return ErrKeyTypeMismatch
	}
	rsaPub, ok := pub.(*rsaPublicKey)
	if !ok || rsaPub.key.N.Cmp(n) != 0 || int64(rsaPub.key.E) != e.Int64() {
		return ErrKeyTypeMismatch
	}
	if new(big.Int).Mod(new(big.Int).Mul(iqmp, q), p).Cmp(big.NewInt(1)) != 0 {
		return ErrKeyTypeMismatch
	}
	return nil
}

func equalBytes(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
