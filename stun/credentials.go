package stun

import (
	"crypto/md5"
)

// LongTermKey derives the STUN long-term credential key
// (RFC 8489 §15.4: MD5(username ":" realm ":" SASLprep(password))).
// Inputs are assumed to already consist of SASLprep-compliant code points.
func LongTermKey(username, realm, password string) []byte {
	h := md5.New()
	h.Write([]byte(username))
	h.Write([]byte{':'})
	h.Write([]byte(realm))
	h.Write([]byte{':'})
	h.Write([]byte(password))
	return h.Sum(nil)
}
