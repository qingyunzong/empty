package openssh

import (
	"encoding/base64"
)

// ParseAuthorizedKey parses one authorized_keys line:
//
//	<type> <base64-blob> [comment]
//
// Certificate type names are rejected; use ParseKnownHostsLine for certs.
func ParseAuthorizedKey(line []byte) (PublicKey, string, error) {
	fields, err := splitKeyLine(line)
	if err != nil {
		return nil, "", err
	}
	blob, err := base64.StdEncoding.DecodeString(fields[1])
	if err != nil {
		return nil, "", err
	}
	key, err := ParsePublicKey(blob)
	if err != nil {
		return nil, "", err
	}
	if key.Type() != fields[0] {
		return nil, "", ErrKeyTypeMismatch
	}
	return key, fields[2], nil
}

// ParseKnownHostsLine parses a known_hosts line and returns the embedded
// public key or certificate. Hostname and marker prefixes are skipped.
func ParseKnownHostsLine(line []byte) (PublicKey, *Certificate, error) {
	fields, err := splitKeyLine(line)
	if err != nil {
		return nil, nil, err
	}
	blob, err := base64.StdEncoding.DecodeString(fields[1])
	if err != nil {
		return nil, nil, err
	}
	if _, isCert := certKeyType(fields[0]); isCert {
		cert, err := ParseCertificate(blob)
		if err != nil {
			return nil, nil, err
		}
		if cert.Type != fields[0] {
			return nil, nil, ErrKeyTypeMismatch
		}
		return nil, cert, nil
	}
	key, err := ParsePublicKey(blob)
	if err != nil {
		return nil, nil, err
	}
	if key.Type() != fields[0] {
		return nil, nil, ErrKeyTypeMismatch
	}
	return key, nil, nil
}

// splitKeyLine extracts the type/base64/comment triple from an SSH key line,
// skipping optional known_hosts marker fields (e.g. "@cert-authority host,...").
func splitKeyLine(line []byte) ([3]string, error) {
	var fields [3]string
	tokens := tokenizeFields(line)
	i := 0
	for i < len(tokens) && len(tokens[i]) > 0 && tokens[i][0] == '@' {
		i++
		if i >= len(tokens) {
			return fields, ErrBadLength
		}
	}
	// Locate the key-type token: it is either the first ordinary token
	// (authorized_keys) or the token following a hostname list in
	// known_hosts. Recognizing the SSH type name avoids ambiguous heuristics.
	if !isKeyTypeName(tokens[i]) {
		i++
		if i >= len(tokens) || !isKeyTypeName(tokens[i]) {
			return fields, ErrBadLength
		}
	}
	if i+1 >= len(tokens) {
		return fields, ErrBadLength
	}
	fields[0] = tokens[i]
	fields[1] = tokens[i+1]
	if i+2 < len(tokens) {
		fields[2] = tokens[i+2]
	}
	if fields[0] == "" || fields[1] == "" {
		return fields, ErrBadLength
	}
	return fields, nil
}

func isKeyTypeName(s string) bool {
	switch s {
	case KeyEd25519, KeyRSA, KeySKEd25519,
		"ecdsa-sha2-nistp256", "ecdsa-sha2-nistp384", "ecdsa-sha2-nistp521",
		"sk-ecdsa-sha2-nistp256@openssh.com",
		"sk-ecdsa-sha2-nistp384@openssh.com",
		"sk-ecdsa-sha2-nistp521@openssh.com",
		"ssh-ed25519-cert-v01@openssh.com",
		"ssh-rsa-cert-v01@openssh.com",
		"sk-ssh-ed25519-cert-v01@openssh.com",
		"ecdsa-sha2-nistp256-cert-v01@openssh.com",
		"ecdsa-sha2-nistp384-cert-v01@openssh.com",
		"ecdsa-sha2-nistp521-cert-v01@openssh.com",
		"sk-ecdsa-sha2-nistp256-cert-v01@openssh.com":
		return true
	}
	return false
}

func tokenizeFields(line []byte) []string {
	var out []string
	start := -1
	for i, c := range line {
		if c == ' ' || c == '\t' || c == '\r' || c == '\n' {
			if start >= 0 {
				out = append(out, string(line[start:i]))
				start = -1
			}
			continue
		}
		if start < 0 {
			start = i
		}
	}
	if start >= 0 {
		out = append(out, string(line[start:]))
	}
	return out
}
