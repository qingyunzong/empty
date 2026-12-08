// Package kerberos implements strict DER decoding and canonical encoding for
// the RFC 4120 KRB_AP_REQ, Ticket, and Authenticator structures processed by a
// Kerberos authentication proxy.
//
// The decoder enforces DER length and tag canonicality, minimal integer and
// boolean encodings, required field order, exact application/context tag
// numbers, UTC GeneralizedTime syntax, and safe non-empty KerberosString
// components. Parsed Realm, PrincipalName, EncryptedData, Checksum,
// EncryptionKey, and AuthorizationData values are returned as ordinary Go
// values and can be re-encoded to canonical DER.
package kerberos
