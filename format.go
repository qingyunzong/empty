package segmentpool

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"strconv"
	"strings"
)

const (
	headerVersion uint32 = 1

	headerKindActive  uint8 = 1
	headerKindStandby uint8 = 2

	headerCRCSize = 4

	frameMagic     uint32 = 0x50535231 // "PSR1" in little-endian byte order.
	frameHeaderLen int64  = FrameOverhead
)

var (
	magicActive  = [8]byte{'W', 'A', 'L', 'S', 'E', 'G', '0', '1'}
	magicStandby = [8]byte{'W', 'A', 'L', 'P', 'O', 'O', 'L', '1'}

	errNotHeader = errors.New("segmentpool: not a segment header")
)

var castagnoli = crc32.MakeTable(crc32.Castagnoli)

// segmentHeader is the fixed-size epoch header stored at offset zero of every
// pooled or published file. Only active headers are created by this package;
// standby headers are recognized so a pool file that was published by an
// interrupted older implementation can be identified and removed safely.
type segmentHeader struct {
	Magic       [8]byte
	Version     uint32
	Kind        uint8
	Flags       uint8
	Reserved    uint16
	Seq         uint64
	Generation  uint64
	CreatedNano int64
	DataStart   int64
	DataLenHint uint64
}

func newHeader(seq uint64, generation uint64, kind uint8) segmentHeader {
	return segmentHeader{
		Magic:       magicActive,
		Version:     headerVersion,
		Kind:        kind,
		Seq:         seq,
		Generation:  generation,
		CreatedNano: timeNowNano(),
		DataStart:   HeaderSize,
	}
}

func encodeHeader(h segmentHeader) []byte {
	buf := make([]byte, HeaderSize)
	copy(buf[0:8], h.Magic[:])
	binary.LittleEndian.PutUint32(buf[8:12], h.Version)
	buf[12] = h.Kind
	buf[13] = h.Flags
	binary.LittleEndian.PutUint16(buf[14:16], h.Reserved)
	binary.LittleEndian.PutUint64(buf[16:24], h.Seq)
	binary.LittleEndian.PutUint64(buf[24:32], h.Generation)
	binary.LittleEndian.PutUint64(buf[32:40], uint64(h.CreatedNano))
	binary.LittleEndian.PutUint64(buf[40:48], uint64(h.DataStart))
	binary.LittleEndian.PutUint64(buf[48:56], h.DataLenHint)
	sum := crc32.Checksum(buf[:HeaderSize-headerCRCSize], castagnoli)
	binary.LittleEndian.PutUint32(buf[HeaderSize-headerCRCSize:], sum)
	return buf
}

func decodeHeader(buf []byte) (segmentHeader, error) {
	var h segmentHeader
	if int64(len(buf)) < HeaderSize {
		return h, errNotHeader
	}
	copy(h.Magic[:], buf[0:8])
	if h.Magic != magicActive && h.Magic != magicStandby {
		return h, errNotHeader
	}
	sum := binary.LittleEndian.Uint32(buf[HeaderSize-headerCRCSize:])
	if crc32.Checksum(buf[:HeaderSize-headerCRCSize], castagnoli) != sum {
		return h, errNotHeader
	}
	h.Version = binary.LittleEndian.Uint32(buf[8:12])
	h.Kind = buf[12]
	h.Flags = buf[13]
	h.Reserved = binary.LittleEndian.Uint16(buf[14:16])
	h.Seq = binary.LittleEndian.Uint64(buf[16:24])
	h.Generation = binary.LittleEndian.Uint64(buf[24:32])
	h.CreatedNano = int64(binary.LittleEndian.Uint64(buf[32:40]))
	h.DataStart = int64(binary.LittleEndian.Uint64(buf[40:48]))
	h.DataLenHint = binary.LittleEndian.Uint64(buf[48:56])
	if h.Version != headerVersion || h.DataStart != HeaderSize {
		return h, errNotHeader
	}
	return h, nil
}

func frameCRC(payload []byte) uint32 {
	var length [4]byte
	binary.LittleEndian.PutUint32(length[:], uint32(len(payload)))
	sum := crc32.Update(0, castagnoli, length[:])
	return crc32.Update(sum, castagnoli, payload)
}

func encodeFrame(payload []byte) []byte {
	buf := make([]byte, frameHeaderLen+int64(len(payload)))
	binary.LittleEndian.PutUint32(buf[0:4], frameMagic)
	binary.LittleEndian.PutUint32(buf[4:8], uint32(len(payload)))
	binary.LittleEndian.PutUint32(buf[8:12], frameCRC(payload))
	buf[12] = 0
	buf[13] = 0
	buf[14] = 0
	buf[15] = 0
	copy(buf[frameHeaderLen:], payload)
	return buf
}

func decodeFrameHeader(buf []byte) (length uint32, crc uint32, err error) {
	if int64(len(buf)) < frameHeaderLen {
		return 0, 0, io.ErrUnexpectedEOF
	}
	if binary.LittleEndian.Uint32(buf[0:4]) != frameMagic {
		return 0, 0, errors.New("segmentpool: invalid record magic")
	}
	length = binary.LittleEndian.Uint32(buf[4:8])
	crc = binary.LittleEndian.Uint32(buf[8:12])
	return length, crc, nil
}

// scanRecords walks frames from dataStart up to limit. It returns the byte
// offset immediately after the last valid frame, the number of frames and
// whether a non-zero, unparseable tail was found. A zero-filled tail (as left
// by a pre-allocated spare) is a clean end, not corruption.
func scanRecords(r io.ReaderAt, dataStart, limit int64) (end int64, count uint64, badTail bool, err error) {
	end = dataStart
	if limit <= dataStart {
		return end, 0, false, nil
	}
	header := make([]byte, frameHeaderLen)
	for end+frameHeaderLen <= limit {
		if _, readErr := r.ReadAt(header, end); readErr != nil {
			if readErr == io.EOF || readErr == io.ErrUnexpectedEOF {
				return end, count, false, nil
			}
			return end, count, false, readErr
		}
		first := binary.LittleEndian.Uint32(header[0:4])
		if first == 0 {
			// Reached the untouched, zero-filled portion of a preallocated
			// segment. Anything after the first zero word is ignored.
			return end, count, false, nil
		}
		length, wantCRC, frameErr := decodeFrameHeader(header)
		if frameErr != nil {
			return end, count, true, nil
		}
		if int64(length) > limit-end-frameHeaderLen {
			return end, count, true, nil
		}
		payload := make([]byte, int(length))
		if length > 0 {
			if _, readErr := r.ReadAt(payload, end+frameHeaderLen); readErr != nil {
				return end, count, true, nil
			}
		}
		if frameCRC(payload) != wantCRC {
			return end, count, true, nil
		}
		end += frameHeaderLen + int64(length)
		count++
	}
	return end, count, false, nil
}

func segmentFileName(seq uint64) string {
	return fmt.Sprintf("seg-%012d.log", seq)
}

func parseSegmentFileName(name string) (uint64, bool) {
	if !strings.HasPrefix(name, "seg-") || !strings.HasSuffix(name, ".log") {
		return 0, false
	}
	raw := strings.TrimSuffix(strings.TrimPrefix(name, "seg-"), ".log")
	if raw == "" {
		return 0, false
	}
	for i := 0; i < len(raw); i++ {
		if raw[i] < '0' || raw[i] > '9' {
			return 0, false
		}
	}
	seq, err := strconv.ParseUint(raw, 10, 64)
	if err != nil {
		return 0, false
	}
	return seq, true
}

func poolFileName(seq uint64, nonce string, state State) string {
	return fmt.Sprintf("seg-%012d-%s.%s", seq, nonce, state)
}

func parsePoolFileName(name string) (seq uint64, nonce string, state State, ok bool) {
	if !strings.HasPrefix(name, "seg-") {
		return 0, "", "", false
	}
	dot := strings.LastIndexByte(name, '.')
	if dot < 0 || dot == len(name)-1 {
		return 0, "", "", false
	}
	state = State(name[dot+1:])
	if state != StateWarming && state != StateReady {
		return 0, "", "", false
	}
	body := name[:dot]
	dash := strings.LastIndexByte(body, '-')
	if dash < 0 {
		return 0, "", "", false
	}
	seqText := body[len("seg-"):dash]
	nonce = body[dash+1:]
	if seqText == "" || nonce == "" {
		return 0, "", "", false
	}
	seq, err := strconv.ParseUint(seqText, 10, 64)
	if err != nil {
		return 0, "", "", false
	}
	return seq, nonce, state, true
}

func headerLooksBlank(buf []byte) bool {
	for _, b := range buf {
		if b != 0 {
			return false
		}
	}
	return true
}

// readHeaderAt reads and classifies the first HeaderSize bytes of a file.
// A short file is returned with its available prefix; callers must treat
// that as short/torn rather than valid.
func readHeaderAt(f *os.File, size int64) (segmentHeader, []byte, error) {
	n := int64(HeaderSize)
	if size < n {
		n = size
	}
	buf := make([]byte, n)
	if n > 0 {
		if _, err := f.ReadAt(buf, 0); err != nil && err != io.EOF {
			return segmentHeader{}, buf, err
		}
	}
	if n < HeaderSize {
		return segmentHeader{}, buf, io.ErrUnexpectedEOF
	}
	h, err := decodeHeader(buf)
	return h, buf, err
}
