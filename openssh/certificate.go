package openssh

// Certificate is a parsed OpenSSH certificate (PROTOCOL.certkeys).
type Certificate struct {
	Type          string
	Nonce         []byte
	Key           PublicKey
	Serial        uint64
	CertType      uint32
	KeyID         string
	Principals    []string
	ValidAfter    uint64
	ValidBefore   uint64
	Critical      map[string]string
	Extensions    map[string]string
	Reserved      []byte
	SignatureKey  PublicKey
	Signature     *Signature
	signedPortion []byte
}

// IsUser reports whether this is a user certificate (cert type 1).
func (c *Certificate) IsUser() bool { return c.CertType == CertUser }

// IsHost reports whether this is a host certificate (cert type 2).
func (c *Certificate) IsHost() bool { return c.CertType == CertHost }

// CriticalOption returns the option payload and presence flag.
func (c *Certificate) CriticalOption(name string) (string, bool) {
	v, ok := c.Critical[name]
	return v, ok
}

// HasExtension reports whether the named extension is present.
func (c *Certificate) HasExtension(name string) bool {
	_, ok := c.Extensions[name]
	return ok
}

// ValidAt reports whether the certificate covers the given Unix timestamp.
// ValidBefore == 0 means the certificate never expires, matching ssh-keygen.
func (c *Certificate) ValidAt(unixTime uint64) bool {
	if unixTime < c.ValidAfter {
		return false
	}
	return c.ValidBefore == 0 || unixTime < c.ValidBefore
}

// ParseCertificate parses an SSH certificate wire blob and validates every
// wire-level monotonicity rule, including strict lexicographic ordering of
// critical options and extensions and absence of trailing bytes.
func ParseCertificate(data []byte) (*Certificate, error) {
	r := newReader(data)
	cert := &Certificate{}
	cert.Type = string(r.string())
	if r.failed() {
		return nil, r.err
	}
	innerType, ok := certKeyType(cert.Type)
	if !ok {
		return nil, ErrUnknownKeyType
	}

	cert.Nonce = r.copyString()
	if r.failed() {
		return nil, r.err
	}
	if len(cert.Nonce) != 32 {
		return nil, ErrNonceLength
	}

	// The embedded public key is one length-prefixed SSH string whose
	// contents are the public-key wire layout with the leading type name
	// omitted (the cert type name already identifies the algorithm).
	key, err := parseCertificateKeyBody(r, innerType)
	if err != nil {
		return nil, err
	}
	cert.Key = key

	cert.Serial = r.u64()
	cert.CertType = r.u32()
	if r.failed() {
		return nil, r.err
	}
	if cert.CertType != CertUser && cert.CertType != CertHost {
		return nil, ErrBadCertificateType
	}
	cert.KeyID = string(r.string())
	if r.failed() {
		return nil, r.err
	}

	principals, err := readZeroOrMoreStrings(r)
	if err != nil {
		return nil, err
	}
	cert.Principals = principals

	cert.ValidAfter = r.u64()
	cert.ValidBefore = r.u64()
	if r.failed() {
		return nil, r.err
	}

	critical, err := readOptions(r, false)
	if err != nil {
		return nil, err
	}
	cert.Critical = critical

	extensions, err := readOptions(r, true)
	if err != nil {
		return nil, err
	}
	cert.Extensions = extensions

	cert.Reserved = r.copyString()
	if r.failed() {
		return nil, r.err
	}
	if len(cert.Reserved) != 0 {
		return nil, ErrTrailingBytes
	}

	caReader, err := nestedReader(r)
	if err != nil {
		return nil, err
	}
	caType := string(caReader.string())
	if caReader.failed() {
		return nil, caReader.err
	}
	if _, isCert := certKeyType(caType); isCert {
		return nil, ErrKeyTypeMismatch
	}
	// The CA key is a standalone public key blob with its own type prefix.
	caKey, err := parsePublicKeyBody(caReader, caType)
	if err != nil {
		return nil, err
	}
	caReader.requireEmpty()
	if caReader.failed() {
		return nil, caReader.err
	}
	cert.SignatureKey = caKey

	// The signature covers every field up to and including the CA (signature)
	// key; only the trailing signature string itself is excluded.
	cert.signedPortion = data[:r.pos]

	sigReader, err := nestedReader(r)
	if err != nil {
		return nil, err
	}
	sig, err := parseSignatureReader(sigReader)
	if err != nil {
		return nil, err
	}
	sigReader.requireEmpty()
	if sigReader.failed() {
		return nil, sigReader.err
	}
	cert.Signature = sig

	r.requireEmpty()
	if r.failed() {
		return nil, r.err
	}

	return cert, nil
}

// Verify cryptographically validates the certificate signature against the
// embedded CA public key over the exact signed wire portion.
func (c *Certificate) Verify() error {
	if c.Signature == nil || c.SignatureKey == nil {
		return ErrSignatureMismatch
	}
	return c.SignatureKey.Verify(c.signedPortion, c.Signature)
}

// nestedReader consumes one length-prefixed string and returns a reader
// scoped to its contents. The outer cursor advances past the whole blob.
func nestedReader(r *reader) (*reader, error) {
	if r.failed() {
		return nil, r.err
	}
	n := int(r.u32())
	if r.failed() {
		return nil, r.err
	}
	if n < 0 || n > r.remaining() {
		r.fail(ErrBadLength)
		return nil, r.err
	}
	sub := newReader(r.buf[r.pos : r.pos+n])
	r.pos += n
	return sub, nil
}

func readZeroOrMoreStrings(r *reader) ([]string, error) {
	sub, err := nestedReader(r)
	if err != nil {
		return nil, err
	}
	var out []string
	for sub.remaining() > 0 {
		s := sub.string()
		if sub.failed() {
			return nil, sub.err
		}
		if len(s) == 0 {
			return nil, ErrBadLength
		}
		out = append(out, string(s))
	}
	return out, nil
}

// readOptions parses a critical-options or extensions blob. Names must be
// unique and appear in strict lexicographic (byte) ascending order. For
// extensions every value must be the empty string; critical options carry a
// nested blob of zero or more SSH strings.
func readOptions(r *reader, extensions bool) (map[string]string, error) {
	sub, err := nestedReader(r)
	if err != nil {
		return nil, err
	}
	out := make(map[string]string)
	var prev string
	first := true
	for sub.remaining() > 0 {
		name := string(sub.string())
		value := sub.copyString()
		if sub.failed() {
			return nil, sub.err
		}
		if len(name) == 0 {
			return nil, ErrBadLength
		}
		if !first && name <= prev {
			if name == prev {
				return nil, ErrDuplicateOption
			}
			return nil, ErrOptionsNotSorted
		}
		if extensions {
			if len(value) != 0 {
				return nil, ErrBadExtension
			}
		} else if err := validateNestedStrings(value); err != nil {
			return nil, err
		}
		out[name] = string(value)
		prev = name
		first = false
	}
	return out, nil
}
