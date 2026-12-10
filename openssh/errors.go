package openssh

import "errors"

// Sentinel errors returned by the parsers. All malformed-input conditions are
// reported as ordinary errors; the package never panics on attacker-controlled
// data.
var (
	ErrTruncated          = errors.New("openssh: truncated wire data")
	ErrTrailingBytes      = errors.New("openssh: trailing bytes after structure")
	ErrBadLength          = errors.New("openssh: length field exceeds input bounds")
	ErrUnknownKeyType     = errors.New("openssh: unknown or unsupported key type")
	ErrBadMPInt           = errors.New("openssh: non-canonical mpint encoding")
	ErrNegativeMPInt      = errors.New("openssh: negative mpint where non-negative value required")
	ErrCheckintMismatch   = errors.New("openssh: private key checkint values do not match")
	ErrBadPadding         = errors.New("openssh: private key alignment padding is not strictly incremental")
	ErrEncryptedKey       = errors.New("openssh: encrypted private keys are not supported")
	ErrBadCipher          = errors.New("openssh: unsupported private key cipher or kdf")
	ErrOptionsNotSorted   = errors.New("openssh: option names are not in strict lexicographic order")
	ErrDuplicateOption    = errors.New("openssh: duplicate option name")
	ErrBadExtension       = errors.New("openssh: extension value must be empty")
	ErrBadCertificateType = errors.New("openssh: certificate type must be user(1) or host(2)")
	ErrKeyTypeMismatch    = errors.New("openssh: certificate and inner key type do not match")
	ErrNonceLength        = errors.New("openssh: certificate nonce must be exactly 32 bytes")
	ErrBadSignature       = errors.New("openssh: malformed signature blob")
	ErrSignatureMismatch  = errors.New("openssh: signature verification failed")
	ErrBadPEM             = errors.New("openssh: expected OPENSSH PRIVATE KEY PEM block")
)
