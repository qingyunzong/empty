package rdb

import "fmt"

// lzfDecompress implements the small LZF variant used by Redis. outLen is the
// exact decoded size declared by the RDB string.
func lzfDecompress(in []byte, outLen int) ([]byte, error) {
	if outLen < 0 {
		return nil, fmt.Errorf("%w: negative LZF output size", ErrMalformedEncoding)
	}
	out := make([]byte, outLen)
	ip, op := 0, 0

	for ip < len(in) {
		ctrl := int(in[ip])
		ip++
		if ctrl < 32 {
			n := ctrl + 1
			if n > len(in)-ip {
				return nil, fmt.Errorf("%w: LZF literal overruns input", ErrMalformedEncoding)
			}
			if n > len(out)-op {
				return nil, fmt.Errorf("%w: LZF output overruns declared size", ErrMalformedEncoding)
			}
			copy(out[op:op+n], in[ip:ip+n])
			ip += n
			op += n
			continue
		}

		n := ctrl >> 5
		if n == 7 {
			if ip >= len(in) {
				return nil, fmt.Errorf("%w: LZF match length overruns input", ErrMalformedEncoding)
			}
			n += int(in[ip])
			ip++
		}
		n += 2
		if ip >= len(in) {
			return nil, fmt.Errorf("%w: LZF back-reference overruns input", ErrMalformedEncoding)
		}
		dist := ((ctrl & 0x1f) << 8) + int(in[ip]) + 1
		ip++
		ref := op - dist
		if ref < 0 {
			return nil, fmt.Errorf("%w: LZF back-reference before output", ErrMalformedEncoding)
		}
		if n > len(out)-op {
			return nil, fmt.Errorf("%w: LZF match overruns declared size", ErrMalformedEncoding)
		}
		// The copy may overlap the source range; copy byte-by-byte in that
		// case, exactly as the LZF reference implementation does.
		if ref+n <= op {
			copy(out[op:op+n], out[ref:ref+n])
		} else {
			for i := 0; i < n; i++ {
				out[op+i] = out[ref+i]
			}
		}
		op += n
	}

	if op != outLen {
		return nil, fmt.Errorf("%w: LZF output size %d, declared %d", ErrMalformedEncoding, op, outLen)
	}
	return out, nil
}
