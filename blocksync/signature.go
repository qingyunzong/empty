package blocksync

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"io"
)

// Signature magic / version markers for the on-wire binary format.
const (
	sigMagic   = uint32(0x53474e42) // "BNGS"
	sigVersion = uint16(1)
)

// Options controls signature and delta generation.
type Options struct {
	// BlockSize is the fixed block length in bytes. Zero means select the
	// block size automatically from the input size.
	BlockSize int
	// StrongHashLen is the number of retained SHA-256 bytes per block; zero
	// means DefaultStrongHashLen. Must be in [1, sha256.Size].
	StrongHashLen int
	// Salt is the per-signature anti-collision salt. A nil slice causes a
	// random salt of SaltLen bytes to be generated; an empty (non-nil) slice
	// disables salting.
	Salt []byte
	// SaltLen is used when a random salt needs to be generated; zero means
	// DefaultSaltLen.
	SaltLen int
}

// BlockSig is the per-block record inside a Signature.
type BlockSig struct {
	Index  int
	Weak   uint32
	Strong []byte
}

// Signature describes a baseline file: the parameters used, the whole-file
// baseline hash, and one record per fixed-size block (the last block may be
// shorter than BlockSize).
type Signature struct {
	BlockSize     int
	StrongHashLen int
	Salt          []byte
	BaseSize      int64
	BaseHash      []byte
	Blocks        []BlockSig
}

func (o Options) normalize(autoSize int) (Options, error) {
	if o.BlockSize == 0 {
		o.BlockSize = autoSize
	}
	if o.BlockSize <= 0 {
		return o, errors.New("blocksync: block size must be positive")
	}
	if o.StrongHashLen == 0 {
		o.StrongHashLen = DefaultStrongHashLen
	}
	if o.StrongHashLen < 1 || o.StrongHashLen > sha256.Size {
		return o, errors.New("blocksync: strong hash length must be in [1, 32]")
	}
	if o.Salt == nil {
		n := o.SaltLen
		if n == 0 {
			n = DefaultSaltLen
		}
		if n < 0 {
			return o, errors.New("blocksync: salt length must be non-negative")
		}
		if n > 0 {
			salt, err := newSalt(n)
			if err != nil {
				return o, err
			}
			o.Salt = salt
		} else {
			o.Salt = []byte{}
		}
	}
	return o, nil
}

// BuildSignature hashes baseline in fixed-size blocks. The whole-file baseline
// hash is computed in the same streaming pass as the block records.
func BuildSignature(baseline io.Reader, baseSize int64, opts Options) (*Signature, error) {
	opts, err := opts.normalize(ChooseBlockSize(baseSize))
	if err != nil {
		return nil, err
	}

	sig := &Signature{
		BlockSize:     opts.BlockSize,
		StrongHashLen: opts.StrongHashLen,
		Salt:          append([]byte(nil), opts.Salt...),
		BaseSize:      baseSize,
	}

	whole := sha256.New()
	buf := make([]byte, opts.BlockSize)
	index := 0
	for {
		n, readErr := io.ReadFull(baseline, buf)
		if n > 0 {
			whole.Write(buf[:n])
			sig.Blocks = append(sig.Blocks, BlockSig{
				Index:  index,
				Weak:   WeakSum(buf[:n]),
				Strong: StrongHash(sig.Salt, buf[:n], sig.StrongHashLen),
			})
			index++
		}
		if readErr == io.EOF || readErr == io.ErrUnexpectedEOF {
			break
		}
		if readErr != nil {
			return nil, readErr
		}
	}
	sig.BaseHash = whole.Sum(nil)
	return sig, nil
}

// WriteTo serializes the signature in a compact self-describing binary format:
//
//	magic(4) version(2) blockSize(4) strongLen(2) saltLen(2)
//	baseSize(8) baseHash(32) blockCount(4)
//	then per block: weak(4) strong(strongLen)
func (s *Signature) WriteTo(w io.Writer) (int64, error) {
	var head bytes.Buffer
	head.Grow(64 + len(s.Salt) + len(s.Blocks)*(4+s.StrongHashLen))
	tmp := make([]byte, 8)
	binary.BigEndian.PutUint32(tmp, sigMagic)
	head.Write(tmp[:4])
	binary.BigEndian.PutUint16(tmp, sigVersion)
	head.Write(tmp[:2])
	binary.BigEndian.PutUint32(tmp, uint32(s.BlockSize))
	head.Write(tmp[:4])
	binary.BigEndian.PutUint16(tmp, uint16(s.StrongHashLen))
	head.Write(tmp[:2])
	binary.BigEndian.PutUint16(tmp, uint16(len(s.Salt)))
	head.Write(tmp[:2])
	binary.BigEndian.PutUint64(tmp, uint64(s.BaseSize))
	head.Write(tmp)
	if len(s.BaseHash) != sha256.Size {
		return 0, errors.New("blocksync: invalid baseline hash length")
	}
	head.Write(s.BaseHash)
	binary.BigEndian.PutUint32(tmp, uint32(len(s.Blocks)))
	head.Write(tmp[:4])
	head.Write(s.Salt)

	bw := byteWriter{w: w}
	bw.write(head.Bytes())
	for _, blk := range s.Blocks {
		binary.BigEndian.PutUint32(tmp, blk.Weak)
		bw.write(tmp[:4])
		if len(blk.Strong) != s.StrongHashLen {
			return bw.n, errors.New("blocksync: inconsistent strong hash length in signature")
		}
		bw.write(blk.Strong)
	}
	return bw.n, bw.err
}

// ReadSignature parses a signature previously written with WriteTo.
func ReadSignature(r io.Reader) (*Signature, error) {
	br := byteReader{r: r}
	head := br.read(4 + 2 + 4 + 2 + 2 + 8 + sha256.Size + 4)
	if br.err != nil {
		return nil, br.err
	}
	pos := 0
	if binary.BigEndian.Uint32(head[pos:]) != sigMagic {
		return nil, errors.New("blocksync: bad signature magic")
	}
	pos += 4
	if binary.BigEndian.Uint16(head[pos:]) != sigVersion {
		return nil, errors.New("blocksync: unsupported signature version")
	}
	pos += 2
	sig := &Signature{}
	sig.BlockSize = int(binary.BigEndian.Uint32(head[pos:]))
	pos += 4
	if sig.BlockSize <= 0 {
		return nil, errors.New("blocksync: invalid block size in signature")
	}
	sig.StrongHashLen = int(binary.BigEndian.Uint16(head[pos:]))
	pos += 2
	if sig.StrongHashLen < 1 || sig.StrongHashLen > sha256.Size {
		return nil, errors.New("blocksync: invalid strong hash length in signature")
	}
	saltLen := int(binary.BigEndian.Uint16(head[pos:]))
	pos += 2
	sig.BaseSize = int64(binary.BigEndian.Uint64(head[pos:]))
	pos += 8
	sig.BaseHash = append([]byte(nil), head[pos:pos+sha256.Size]...)
	pos += sha256.Size
	blockCount := int(binary.BigEndian.Uint32(head[pos:]))
	if blockCount < 0 {
		return nil, errors.New("blocksync: invalid block count in signature")
	}
	if saltLen > 0 {
		sig.Salt = br.read(saltLen)
		if br.err != nil {
			return nil, br.err
		}
	} else {
		sig.Salt = []byte{}
	}

	sig.Blocks = make([]BlockSig, 0, blockCount)
	for i := 0; i < blockCount; i++ {
		weakBytes := br.read(4)
		if br.err != nil {
			return nil, br.err
		}
		strong := br.read(sig.StrongHashLen)
		if br.err != nil {
			return nil, br.err
		}
		sig.Blocks = append(sig.Blocks, BlockSig{
			Index:  i,
			Weak:   binary.BigEndian.Uint32(weakBytes),
			Strong: strong,
		})
	}
	return sig, nil
}

type byteReader struct {
	r   io.Reader
	err error
}

func (b *byteReader) read(n int) []byte {
	buf := make([]byte, n)
	if b.err != nil {
		return buf
	}
	_, b.err = io.ReadFull(b.r, buf)
	return buf
}

type byteWriter struct {
	w   io.Writer
	n   int64
	err error
}

func (b *byteWriter) write(p []byte) {
	if b.err != nil {
		return
	}
	var n int
	n, b.err = b.w.Write(p)
	b.n += int64(n)
}
