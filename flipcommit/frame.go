package flipcommit

import (
	"bufio"
	"encoding/binary"
	"encoding/json"
	"hash/crc32"
	"io"
	"os"
)

// Frame layout, all multi-byte integers big-endian:
//
//	offset  size  field
//	0       4     magic "FLIP"
//	4       1     frame version (1)
//	5       4     payload length N
//	9       4     CRC32-IEEE of the payload
//	13      N     JSON CommitRecord payload
//
// The CRC lives in the fixed header and covers the payload only.
//
// A frame is considered a complete commit only when the whole header,
// payload and CRC are present and the checksum matches. Anything after the
// last valid frame is a torn/corrupt tail and is truncated on recovery.
const (
	frameMagic           = "FLIP"
	frameVersion    byte = 1
	frameHeaderSize      = 13
	maxFramePayload      = 64 << 20
)

var crcTable = crc32.MakeTable(crc32.IEEE)

func encodeFrame(rec *CommitRecord) ([]byte, error) {
	payload, err := json.Marshal(rec)
	if err != nil {
		return nil, err
	}
	frame := make([]byte, 0, frameHeaderSize+len(payload))
	frame = append(frame, frameMagic...)
	frame = append(frame, frameVersion)
	var field [4]byte
	binary.BigEndian.PutUint32(field[:], uint32(len(payload)))
	frame = append(frame, field[:]...)
	binary.BigEndian.PutUint32(field[:], crc32.Checksum(payload, crcTable))
	frame = append(frame, field[:]...)
	frame = append(frame, payload...)
	return frame, nil
}

// scanLog replays every valid frame in path. It returns the decoded commit
// records and validEnd, the byte offset immediately after the last complete
// valid frame. A clean EOF yields validEnd equal to the file size; a torn
// or checksum-invalid tail yields the start offset of the bad frame.
func scanLog(path string) (records []CommitRecord, validEnd int64, err error) {
	file, err := os.Open(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, 0, nil
		}
		return nil, 0, err
	}
	defer file.Close()

	reader := bufio.NewReader(file)
	var offset int64
	for {
		header := make([]byte, frameHeaderSize)
		n, readErr := io.ReadFull(reader, header)
		if readErr == io.EOF && n == 0 {
			return records, offset, nil
		}
		if readErr != nil {
			// Short header (ErrUnexpectedEOF) or any other read problem:
			// everything from offset onward is an invalid tail.
			return records, offset, nil
		}
		if string(header[0:4]) != frameMagic || header[4] != frameVersion {
			return records, offset, nil
		}
		payloadLen := binary.BigEndian.Uint32(header[5:9])
		wantCRC := binary.BigEndian.Uint32(header[9:13])
		if payloadLen == 0 || payloadLen > maxFramePayload {
			return records, offset, nil
		}

		payload := make([]byte, payloadLen)
		if _, readErr := io.ReadFull(reader, payload); readErr != nil {
			return records, offset, nil
		}
		if crc32.Checksum(payload, crcTable) != wantCRC {
			return records, offset, nil
		}

		var rec CommitRecord
		if err := json.Unmarshal(payload, &rec); err != nil {
			return records, offset, nil
		}
		records = append(records, rec)
		offset += int64(frameHeaderSize + payloadLen)
	}
}

// writeFull writes all of p to w, retrying short writes.
func writeFull(w io.Writer, p []byte) error {
	for len(p) > 0 {
		n, err := w.Write(p)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		p = p[n:]
	}
	return nil
}
