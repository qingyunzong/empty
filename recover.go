package wal

import (
	"bufio"
	"encoding/binary"
	"errors"
	"hash/crc32"
	"io"
	"os"
)

// Record is one intact record recovered from the current ring generation.
type Record struct {
	// Seq is the process-wide monotonic sequence assigned before a record is written.
	Seq uint64
	// Cycle is the physical wrap generation in which the record was written.
	Cycle uint64
	// Offset is the record start relative to the data region.
	Offset int64
	// Payload is a private copy of the record payload.
	Payload []byte
}

// Report describes the authoritative contiguous prefix recovered from a ring.
type Report struct {
	// Capacity is the data-region capacity in bytes.
	Capacity int64
	// Cycle is the authoritative wrap generation.
	Cycle uint64
	// NextSeq is the sequence the next appended record should use.
	NextSeq uint64
	// WriteOffset is the data-relative offset where the next write starts.
	WriteOffset int64
	// TornOffset is the data-relative offset of the first rejected byte.
	// It is -1 when the complete region ended cleanly.
	TornOffset int64
	// SuperblockSeq is the selected durable superblock copy sequence.
	SuperblockSeq uint64
	// Records are the validated, in-order current-generation records.
	Records []Record
}

// Recover opens path read-only and returns the safe current-generation prefix.
//
// Recovery never scans ahead past a torn, invalid, or older-generation frame.
// Intact records left in front of the current write frontier from an earlier
// wrap cycle are therefore treated as stale residue and are not replayed.
func Recover(path string) (*Report, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	return recoverFromFile(file, defaultMaxPayload)
}

// DataOffset returns the absolute file offset at which the circular data region
// starts. The first two 512-byte slots store redundant generation anchors.
func DataOffset() int64 {
	return dataOffset
}

// Replay recovers path and invokes fn for every validated record in order.
// If fn returns an error, Replay stops and returns that error.
func Replay(path string, fn func(Record) error) (*Report, error) {
	report, err := Recover(path)
	if err != nil {
		return report, err
	}
	for _, record := range report.Records {
		if err := fn(record); err != nil {
			return report, err
		}
	}
	return report, nil
}

func recoverFromFile(file *os.File, maxPayload int) (*Report, error) {
	report, _, err := loadRecovery(file, maxPayload)
	return report, err
}

func loadRecovery(file *os.File, maxPayload int) (*Report, *superblock, error) {
	info, err := file.Stat()
	if err != nil {
		return nil, nil, err
	}

	best, err := readBestSuperblock(file)
	if err != nil {
		return nil, nil, err
	}

	var capacity int64
	if best != nil {
		capacity = int64(best.Capacity)
	} else {
		capacity = info.Size() - dataOffset
	}
	if capacity < minCapacity {
		return nil, nil, ErrCapacityTooSmall
	}

	report, err := scanChain(file, capacity, best, maxPayload)
	if err != nil {
		return nil, nil, err
	}
	if best != nil {
		report.SuperblockSeq = best.SlotSeq
	}
	return report, best, nil
}

func readBestSuperblock(file *os.File) (*superblock, error) {
	var best *superblock
	for slot := 0; slot < metaSlotCount; slot++ {
		var raw [superblockSize]byte
		n, err := file.ReadAt(raw[:], int64(slot)*metaSlotSize)
		if err != nil && !errors.Is(err, io.EOF) && !errors.Is(err, io.ErrUnexpectedEOF) {
			return nil, err
		}
		if n == 0 {
			continue
		}
		sb, err := decodeSuperblock(raw[:n])
		if err != nil {
			continue
		}
		if best == nil || sb.SlotSeq > best.SlotSeq {
			best = sb
		}
	}
	return best, nil
}

func scanChain(reader io.ReaderAt, capacity int64, anchor *superblock, maxPayload int) (*Report, error) {
	section := io.NewSectionReader(reader, dataOffset, capacity)
	buffered := bufio.NewReaderSize(section, 32<<10)
	report := &Report{
		Capacity:   capacity,
		TornOffset: -1,
	}
	if anchor != nil {
		report.Cycle = anchor.Cycle
		report.NextSeq = anchor.NextSeq
	}

	var chainCycle uint64
	var nextSeq uint64
	chainStarted := false

	offset := int64(0)
	for {
		var headerBytes [headerSize]byte
		headerN, err := io.ReadFull(buffered, headerBytes[:])
		if err != nil {
			if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
				if headerN > 0 || offset < capacity {
					report.TornOffset = offset
				}
			} else {
				return nil, err
			}
			break
		}

		header, err := decodeFrameHeader(headerBytes[:], maxPayload)
		if err != nil {
			report.TornOffset = offset
			break
		}

		length := frameLength(header.PayloadLen)
		if offset+length > capacity {
			report.TornOffset = offset
			break
		}

		if !chainStarted {
			if anchor != nil && header.Cycle < anchor.Cycle {
				// The anchor advanced to a later wrap whose first write is not
				// durable. Do not chain the older generation still at offset 0.
				report.TornOffset = offset
				break
			}
			chainCycle = header.Cycle
			nextSeq = header.Seq
			chainStarted = true
			report.Cycle = chainCycle
			report.NextSeq = nextSeq
		} else if header.Cycle != chainCycle || header.Seq != nextSeq {
			report.TornOffset = offset
			break
		}

		payload := make([]byte, header.PayloadLen)
		if _, err := io.ReadFull(buffered, payload); err != nil {
			report.TornOffset = offset
			break
		}

		var trailer [crcSize]byte
		if _, err := io.ReadFull(buffered, trailer[:]); err != nil {
			report.TornOffset = offset
			break
		}
		if crc32.ChecksumIEEE(payload) != binary.LittleEndian.Uint32(trailer[:]) {
			report.TornOffset = offset
			break
		}

		report.Records = append(report.Records, Record{
			Seq:     header.Seq,
			Cycle:   header.Cycle,
			Offset:  offset,
			Payload: payload,
		})
		offset += length
		report.WriteOffset = offset
		nextSeq = header.Seq + 1
		report.NextSeq = nextSeq
	}

	if !chainStarted && anchor != nil {
		report.Cycle = anchor.Cycle
		report.NextSeq = anchor.NextSeq
	}
	return report, nil
}
