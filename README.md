# Kerberos V5 Strict DER Package

`kerberos` is a dependency-free Go package for strict DER decoding and canonical
encoding of the RFC 4120 structures used by an authentication proxy:

- `AP-REQ` (`[APPLICATION 14]`)
- `Ticket` (`[APPLICATION 1]`)
- `Authenticator` (`[APPLICATION 2]`)
- `Realm`, `PrincipalName`, `EncryptedData`, `Checksum`, `EncryptionKey`
- ordered `AuthorizationData` lists

Module import path:

```go
import krb "prescreen.local/ps-3d03e5c522/kerberos"
```

## Usage

```go
apReq, err := krb.ParseAPREQ(clientDER)
if err != nil {
    return reject(err)
}

realm := apReq.Ticket.Realm
serviceName := apReq.Ticket.SName.Components
encryptedTicket := apReq.Ticket.EncPart
clientRealm := apReq.Authenticator.Realm
clientName := apReq.Authenticator.CName.Components
authz := apReq.Authenticator.AuthorizationData

canonicalDER, err := apReq.Encode()
```

The package also exposes `ParseTicket`, `ParseAuthenticator`,
`ParsePrincipalName`, `ParseEncryptedData`, `ParseAuthorizationData`,
`ParseMessage`, and matching `Encode` methods/package functions. `ParseMessage`
dispatches the supported application tags and rejects unknown application
numbers.

## Strict Rules

- Rejects indefinite length (`0x80`), non-minimal long lengths, leading zero
  length octets, and lengths exceeding the available slice.
- Validates minimal DER tag encoding and exact application/context/universal
  tags. Kerberos explicit wrapping is required; primitive context-tag
  variants are not accepted.
- Rejects non-canonical BOOLEAN values and non-minimal INTEGER leading zeros
  or sign-extension octets.
- Enforces schema field order and rejects duplicate, missing, unknown, or
  trailing fields. Optional fields preserve presence through `Has...` flags.
- Requires `KerberosTime` as exactly `YYYYMMDDHHMMSSZ` in UTC, validates
  calendar dates and leap years, and rejects missing `Z`, offsets, fractional
  forms, and second `60`.
- Validates KerberosString bytes as IA5-compatible text and rejects empty
  principal component lists/elements and CR, LF, NUL, DEL, and other control
  characters in principal/realm text.
- Preserves `EncryptedData.EType`, optional `KVNO`, ciphertext bytes, and every
  `AuthorizationEntry{ADType, ADData}` in order.
- Encoders emit minimal lengths and canonical integers; round-trip tests verify
  that successful parses re-encode to the same canonical value.

Returned byte slices such as ciphertext and `ADData` alias the input byte
slice. String fields are copied. Callers that retain or reuse the network
buffer should copy the byte slices before asynchronous use.

## Verification

```sh
go test ./... -count=1
go test -race ./... -count=1

go test ./kerberos -fuzz=FuzzParseAPREQ -fuzztime=30s
go test ./kerberos -fuzz=FuzzParseTicket -fuzztime=30s
go test ./kerberos -fuzz=FuzzParseAuthenticator -fuzztime=30s
go test ./kerberos -fuzz=FuzzParsePrincipalName -fuzztime=20s
go test ./kerberos -fuzz=FuzzParseAuthorizationData -fuzztime=20s

GOMAXPROCS=1 go test ./kerberos -run '^$' \
  -bench '^BenchmarkParseAPREQ$' -benchtime=1s -count=1 -benchmem
```

The included fuzz targets mutate realistically encoded seeds and require every
successful parse to encode and reparse without a value mismatch. The race
suite and fuzz targets pass in this workspace. On the development host, the
single-core full `AP-REQ` benchmark is around 0.95-1.45 microseconds per
parse depending on host contention, corresponding to roughly 0.69-1.05
million strict parses/second; the compact/Ticket/Authenticator benchmarks are
faster. Allocator reports show only the expected copied strings and component
slice growth, with no package-level cache or unbounded retained state.
