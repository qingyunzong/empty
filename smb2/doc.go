// Package smb2 implements a memory-bounded SMB2/SMB3 frame codec for gateway
// pre-screening.
//
// DecodeFrame parses single messages and NextCommand compound chains without
// following circular offsets. Every link is required to advance monotonically
// and remain 8-byte aligned. Variable SMB2_CREATE_CONTEXT,
// SMB2_NEGOTIATE_CONTEXT, security buffer, and compression transform range is
// explicitly bounds-checked before slicing.
//
// Decoded byte slices alias the input buffer to keep the common compound
// round-trip allocation-free beyond the command slice. Callers must keep the
// input unchanged while using the decoded frame. MarshalFrame accepts a
// reusable destination buffer and returns an error instead of panicking on
// invalid input.
package smb2
