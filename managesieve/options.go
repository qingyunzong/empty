package managesieve

// DefaultMaxLiteral is the default per-literal (per-script) size cap: 8 MiB.
const DefaultMaxLiteral = 8 << 20

// DefaultMaxLine is the default cap on a single control line measured in
// bytes, excluding literal payload bytes and the literal header CRLF.
const DefaultMaxLine = 64 << 10

// Option configures a Decoder.
type Option func(*Decoder)

// WithMaxLiteral sets the maximum accepted declared literal size in bytes.
// It also bounds any single literal payload accumulated by a Reader.
func WithMaxLiteral(n int64) Option {
	return func(d *Decoder) { d.maxLiteral = n }
}

// WithMaxLine sets the maximum accepted control-line length in bytes. The
// bound covers every non-literal byte of a line, including the terminating
// CRLF; literal payload bytes are never counted.
func WithMaxLine(n int) Option {
	return func(d *Decoder) { d.maxLine = n }
}

// WithStrictUTF8 toggles strict UTF-8 validation of atoms and quoted-string
// contents. Validation is enabled by default.
func WithStrictUTF8(strict bool) Option {
	return func(d *Decoder) d.strictUTF8 = strict }
}

// WithInitialBuffer sets the initial internal buffer capacity. The buffer
// still grows on demand up to the configured protocol limits.
func WithInitialBuffer(n int) Option {
	return func(d *Decoder) {
		if n > 0 {
			d.buf = make([]byte, 0, n)
		}
	}
}

// isAtomChar reports whether b is an RFC 5804 ATOM-CHAR: any printable ASCII
// byte except space, "(" and ")". Structural bytes such as quotes, braces,
// CR/LF are handled explicitly by the caller, so they never reach this check.
func isAtomChar(b byte) bool {
	if b < 0x21 || b > 0x7e {
		return false
	}
	return b != '(' && b != ')'
}

// isQuoteTextChar reports whether b is allowed unescaped inside a quoted
// string: printable ASCII other than quote and backslash. High bytes are
// handled separately as part of strict UTF-8 validation.
func isQuoteTextChar(b byte) bool {
	if b < 0x20 || b == 0x7f {
		return false
}
	return b != '"' && b != '\\'
}
