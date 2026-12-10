// Package openssh is a zero-dependency parser and validator for OpenSSH
// binary key and certificate wire formats.
//
// It handles the unencrypted openssh-key-v1 private-key container, public
// keys (ssh-ed25519, ssh-rsa, ecdsa-sha2-nistp*, and the sk-* security-key
// variants), and host/user certificates (*-cert-v01@openssh.com).
//
// All length-prefixed structures are bounds checked, all mpint values must use
// the canonical RFC 4251 encoding, private-key checkint words must match, the
// block-alignment padding must be the strictly incremental sequence
// 1,2,...,n, and certificate critical options and extensions must appear in
// strict lexicographic order without duplicates. Trailing octets anywhere in
// the wire data are rejected. Malformed input is reported through errors; the
// package never panics on untrusted data.
package openssh
