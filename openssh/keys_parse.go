package openssh

import (
	"crypto/ed25519"
	"crypto/rsa"
)

// ParsePublicKey parses an SSH public-key wire blob. Certificate type names
// are rejected; use ParseCertificate for those.
func ParsePublicKey(data []byte) (PublicKey, error) {
	r := newReader(data)
	typ := string(r.string())
	if r.failed() {
		return nil, r.err
	}
	if _, isCert := certKeyType(typ); isCert {
		return nil, ErrKeyTypeMismatch
	}
	key, err := parsePublicKeyBody(r, typ)
	if err != nil {
		return nil, err
	}
	r.requireEmpty()
	if r.failed() {
		return nil, r.err
	}
	return key, nil
}

func parsePublicKeyBody(r *reader, typ string) (PublicKey, error) {
	switch {
	case typ == KeyEd25519:
		raw := r.string()
		if r.failed() {
			return nil, r.err
		}
		if len(raw) != ed25519.PublicKeySize {
			return nil, ErrBadLength
		}
		return &ed25519PublicKey{
			name: typ,
			key:  ed25519.PublicKey(append([]byte(nil), raw...)),
		}, nil

	case typ == KeyRSA:
		e := r.mpint(true)
		n := r.mpint(true)
		if r.failed() {
			return nil, r.err
		}
		if e == nil || n == nil || e.Sign() <= 0 || n.Sign() <= 0 {
			return nil, ErrNegativeMPInt
		}
		if !e.IsInt64() || e.Int64() < 2 {
			return nil, ErrNegativeMPInt
		}
		// Bound attacker-controlled integers to a realistic maximum modulus
		// (16384-bit RSA) to prevent memory/CPU exhaustion via huge mpints.
		if n.BitLen() > maxRSABits || e.BitLen() > maxExponentBits {
			return nil, ErrBadLength
		}
		return &rsaPublicKey{key: rsa.PublicKey{N: n, E: int(e.Int64())}}, nil

	case typ == ecdsaName("nistp256") || typ == ecdsaName("nistp384") || typ == ecdsaName("nistp521"):
		curve := string(r.string())
		point := r.string()
		if r.failed() {
			return nil, r.err
		}
		if ecdsaName(curve) != typ {
			return nil, ErrKeyTypeMismatch
		}
		key, err := parseECDSAPoint(curve, point)
		if err != nil {
			return nil, err
		}
		return &ecdsaPublicKey{name: typ, curve: curve, key: key}, nil

	case typ == KeySKEd25519:
		raw := r.string()
		app := r.string()
		if r.failed() {
			return nil, r.err
		}
		if len(raw) != ed25519.PublicKeySize || len(app) == 0 {
			return nil, ErrBadLength
		}
		return &skEd25519PublicKey{
			application: string(app),
			key:         ed25519.PublicKey(append([]byte(nil), raw...)),
		}, nil

	case typ == skECDSAName("nistp256") || typ == skECDSAName("nistp384") || typ == skECDSAName("nistp521"):
		curve := string(r.string())
		point := r.string()
		app := r.string()
		if r.failed() {
			return nil, r.err
		}
		if skECDSAName(curve) != typ || len(app) == 0 {
			return nil, ErrKeyTypeMismatch
		}
		key, err := parseECDSAPoint(curve, point)
		if err != nil {
			return nil, err
		}
		return &skECDSAPublicKey{
			name:        typ,
			curve:       curve,
			application: string(app),
			key:         key,
		}, nil

	default:
		return nil, ErrUnknownKeyType
	}
}

// parseCertificateKeyBody parses the public-key payload embedded inside a
// certificate. Per PROTOCOL.certkeys the cert type name already identifies
// the algorithm, so the embedded field carries only the key-specific data
// (no repeated type string).
func parseCertificateKeyBody(r *reader, innerType string) (PublicKey, error) {
	switch {
	case innerType == KeyEd25519:
		raw := r.string()
		if r.failed() {
			return nil, r.err
		}
		if len(raw) != ed25519.PublicKeySize {
			return nil, ErrBadLength
		}
		return &ed25519PublicKey{
			name: innerType,
			key:  ed25519.PublicKey(append([]byte(nil), raw...)),
		}, nil

	case innerType == KeyRSA:
		e := r.mpint(true)
		n := r.mpint(true)
		if r.failed() {
			return nil, r.err
		}
		if e == nil || n == nil || e.Sign() <= 0 || n.Sign() <= 0 ||
			!e.IsInt64() || e.Int64() < 2 {
			return nil, ErrNegativeMPInt
		}
		return &rsaPublicKey{key: rsa.PublicKey{N: n, E: int(e.Int64())}}, nil

	case innerType == ecdsaName("nistp256") || innerType == ecdsaName("nistp384") || innerType == ecdsaName("nistp521"):
		curve := string(r.string())
		point := r.string()
		if r.failed() {
			return nil, r.err
		}
		if ecdsaName(curve) != innerType {
			return nil, ErrKeyTypeMismatch
		}
		key, err := parseECDSAPoint(curve, point)
		if err != nil {
			return nil, err
		}
		return &ecdsaPublicKey{name: innerType, curve: curve, key: key}, nil

	case innerType == KeySKEd25519:
		raw := r.string()
		app := r.string()
		if r.failed() {
			return nil, r.err
		}
		if len(raw) != ed25519.PublicKeySize || len(app) == 0 {
			return nil, ErrBadLength
		}
		return &skEd25519PublicKey{
			application: string(app),
			key:         ed25519.PublicKey(append([]byte(nil), raw...)),
		}, nil

	case innerType == skECDSAName("nistp256") || innerType == skECDSAName("nistp384") || innerType == skECDSAName("nistp521"):
		curve := string(r.string())
		point := r.string()
		app := r.string()
		if r.failed() {
			return nil, r.err
		}
		if skECDSAName(curve) != innerType || len(app) == 0 {
			return nil, ErrKeyTypeMismatch
		}
		key, err := parseECDSAPoint(curve, point)
		if err != nil {
			return nil, err
		}
		return &skECDSAPublicKey{
			name:        innerType,
			curve:       curve,
			application: string(app),
			key:         key,
		}, nil

	default:
		return nil, ErrUnknownKeyType
	}
}
