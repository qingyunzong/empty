// Package blocksync implements an rsync/librsync-style three-phase block
// delta protocol using only the Go standard library:
//
//  1. The receiver builds a block [Signature] (weak rolling checksum plus a
//     salted, truncated SHA-256 strong hash per fixed-size block) of its
//     baseline file.
//  2. The sender scans the new version with an O(1)-per-byte rolling window
//     and emits a [Delta] made only of COPY block references and LITERAL
//     payloads.
//  3. The receiver atomically reconstructs the new file from the old baseline
//     and the delta, rejecting any baseline/payload mismatch through whole
//     file SHA-256 integrity guards.
package blocksync

// weakMod is the modulus (2^16) of the Adler-32 variant. Both running sums
// are kept inside this modulus.
const weakMod = 1 << 16

// WeakSum computes the Adler-32 variant over block:
//
//	a = sum(x_i)                 mod 65536
//	b = sum((L - i) * x_i)       mod 65536
//
// where L is len(block) and i is the zero-based byte index. The two 16-bit
// sums are packed into one uint32 (b in the high half, a in the low half).
func WeakSum(block []byte) uint32 {
	// Signed 64-bit accumulators prevent wrap-around before the final modular
	// reduction; an unsigned sum could wrap on large blocks and corrupt b.
	var a, b int64
	for i, x := range block {
		a += int64(x)
		b += int64(len(block)-i) * int64(x)
	}
	return uint32((mod16(b) << 16) | mod16(a))
}

// Roller maintains the weak checksum of a fixed-length byte window so that
// sliding the window by one position is an O(1) operation.
type Roller struct {
	blockSize int
	// Signed full-width running sums (not reduced mod 65536 between steps).
	// They must stay signed: intermediate subtractions in the O(1) roll can
	// be negative, and an unsigned accumulator would wrap into a huge value.
	// The modular reduction is applied only when the packed value is read.
	a int64
	b int64
}

// NewRoller initialises a Roller for windows of blockSize bytes over window.
func NewRoller(window []byte, blockSize int) *Roller {
	var a, b int64
	for i, x := range window {
		a += int64(x)
		b += int64(len(window)-i) * int64(x)
	}
	return &Roller{blockSize: blockSize, a: a, b: b}
}

// Advance slides the window one byte: leave leaves the window on the left and
// enter enters it on the right. For the definition
// b = sum((L-i)*x_i), sliding from (x_0..x_{L-1}) to (x_1..x_{L-1}, enter):
//
//	a' = a - leave + enter
//	b' = b + a - (L+1)*leave + enter
//
// The identity holds on the exact (unreduced) sums, so no intermediate
// modular reduction is performed.
func (r *Roller) Advance(leave, enter byte) uint32 {
	l := int64(leave)
	e := int64(enter)
	newB := r.b + r.a - int64(r.blockSize+1)*l + e
	newA := r.a - l + e
	r.b = newB
	r.a = newA
	return r.Value()
}

// Value returns the packed (b, a) weak checksum of the current window.
func (r *Roller) Value() uint32 {
	return uint32((mod16(r.b) << 16) | mod16(r.a))
}

// mod16 reduces a signed running sum into the 16-bit weak-checksum field.
func mod16(v int64) uint64 {
	m := v % weakMod
	if m < 0 {
		m += weakMod
	}
	return uint64(m)
}
