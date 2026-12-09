package openvpnframe

import (
	"crypto/hmac"
	"crypto/md5"
	"crypto/sha1"
	"crypto/sha256"
	"hash"
)

// Standard OpenVPN tls-auth HMAC tail lengths.
const (
	// AuthLenMD5 is the 16-byte MD5 digest tail.
	AuthLenMD5 = md5.Size
	// AuthLenSHA1 is the 20-byte SHA-1 digest tail (OpenVPN default).
	AuthLenSHA1 = sha1.Size
	// AuthLenSHA256 is the 32-byte SHA-256 digest tail.
	AuthLenSHA256 = sha256.Size
)

// SHA1New returns a SHA-1 hash constructor for HMAC verification.
func SHA1New() hash.Hash { return sha1.New() }

// SHA256New returns a SHA-256 hash constructor for HMAC verification.
func SHA256New() hash.Hash { return sha256.New() }

// MD5New returns an MD5 hash constructor for HMAC verification.
func MD5New() hash.Hash { return md5.New() }

// ComputeHMAC returns HMAC(newHash, key) over prefix.
func ComputeHMAC(key, prefix []byte, newHash func() hash.Hash) []byte {
	mac := hmac.New(newHash, key)
	_, _ = mac.Write(prefix)
	return mac.Sum(nil)
}

// VerifyHMAC reports whether tail is a constant-time-valid HMAC of prefix
// under key. A nil hash constructor or empty tail yields false.
func VerifyHMAC(key, prefix, tail []byte, newHash func() hash.Hash) bool {
	if newHash == nil || len(tail) == 0 {
		return false
	}
	mac := hmac.New(newHash, key)
	_, _ = mac.Write(prefix)
	expected := mac.Sum(nil)
	return hmac.Equal(expected, tail)
}

// VerifyAuthTail verifies the Frame's reserved AuthTail against the bytes
// preceding it using the supplied key and hash constructor. A frame whose
// tail was truncated is rejected earlier by Decode's WithAuthTail policy and
// never reaches this method with a short tail.
func (f *Frame) VerifyAuthTail(key []byte, newHash func() hash.Hash) bool {
	if f.AuthLen == 0 || len(f.AuthTail) != f.AuthLen {
		return false
	}
	return VerifyHMAC(key, f.SignedPrefix(), f.AuthTail, newHash)
}

// CheckAuthTailBoundary validates that a fixed-length auth tail of want
// bytes can be reserved from a body of bodyLen bytes. On success it returns
// the start offset of the tail within the body.
func CheckAuthTailBoundary(bodyLen, want int) (tailStart int, err error) {
	if want < 0 {
		return 0, boundaryError(ErrInvalidAuthLength, "auth-tail", 0, want, bodyLen)
	}
	if bodyLen < want {
		return 0, boundaryError(ErrTruncatedAuthTail, "hmac-auth-tail", 0, want, bodyLen)
	}
	return bodyLen - want, nil
}
