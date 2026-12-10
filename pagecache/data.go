package pagecache

import (
	"encoding/binary"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"strconv"
)

const (
	// DataFileName is the data-file name inside an Open directory.
	DataFileName = "pages.db"
	// WALFileName is the write-ahead-log file name inside an Open directory.
	WALFileName = "wal.log"

	superBlockMagic   = uint32(0x50434743) // "PCGC"
	superBlockVersion = uint32(1)
	superBlockSize    = 4096
	sbOffCRC          = 12

	blockHeaderSize = 32
	// blockOffID ... fixed header offsets (all little-endian).
	blockOffMagic = 0  // 4 bytes, equals page id low watermark marker frameMagic value
	blockOffID    = 4  // uint64 page id
	blockOffLSN   = 12 // uint64 page LSN
	blockOffFlags = 20 // uint32 reserved flags
	blockOffCRC   = 24 // uint32 IEEE CRC over header[0:20] + payload

	frameMagic = uint32(0x57414c46) // "WALF"
)

var crcTable = crc32.MakeTable(crc32.IEEE)

func putUint64(b []byte, off int, v uint64) { binary.LittleEndian.PutUint64(b[off:], v) }
func putUint32(b []byte, off int, v uint32) { binary.LittleEndian.PutUint32(b[off:], v) }
func uint64At(b []byte, off int) uint64     { return binary.LittleEndian.Uint64(b[off:]) }
func uint32At(b []byte, off int) uint32     { return binary.LittleEndian.Uint32(b[off:]) }

func checksum(b ...[]byte) uint32 {
	h := crc32.New(crcTable)
	for _, chunk := range b {
		_, _ = h.Write(chunk)
	}
	return h.Sum32()
}

// dataStore owns the paged data file. Page id n occupies block n+1 (block 0
// is the superblock), so each page lives at a fixed offset and page writes
// are in-place overwrites protected by an embedded checksum.
type dataStore struct {
	f        *os.File
	pageSize int
}

func openOrCreateData(dir string, pageSize int) (*dataStore, bool, error) {
	path := filepath.Join(dir, DataFileName)
	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, false, err
	}
	ds := &dataStore{f: f, pageSize: pageSize}

	info, err := f.Stat()
	if err != nil {
		_ = f.Close()
		return nil, false, err
	}
	created := info.Size() == 0
	if created {
		if err := ds.writeSuperBlock(pageSize); err != nil {
			_ = f.Close()
			return nil, false, err
		}
	} else {
		if err := ds.readSuperBlock(pageSize); err != nil {
			_ = f.Close()
			return nil, false, err
		}
	}
	return ds, created, nil
}

func (d *dataStore) writeSuperBlock(pageSize int) error {
	buf := make([]byte, superBlockSize)
	putUint32(buf, 0, superBlockMagic)
	putUint32(buf, 4, superBlockVersion)
	putUint32(buf, 8, uint32(pageSize))
	putUint32(buf, sbOffCRC, crc32.ChecksumIEEE(buf[:sbOffCRC]))
	if _, err := d.f.WriteAt(buf, 0); err != nil {
		return err
	}
	return d.f.Sync()
}

func (d *dataStore) readSuperBlock(expectedPageSize int) error {
	buf := make([]byte, superBlockSize)
	if _, err := d.f.ReadAt(buf, 0); err != nil && err != io.EOF {
		return err
	}
	if uint32At(buf, 0) != superBlockMagic || uint32At(buf, 4) != superBlockVersion {
		return ErrTornPage
	}
	got := int(uint32At(buf, 8))
	if got != expectedPageSize {
		return errPageSizeMismatch(got, expectedPageSize)
	}
	stored := uint32At(buf, 12)
	if stored != crc32.ChecksumIEEE(buf[:sbOffCRC]) {
		return ErrTornPage
	}
	return nil
}

func (d *dataStore) pageOffset(id uint64) int64 {
	return int64(superBlockSize) + int64(id)*int64(d.pageSize+blockHeaderSize)
}

// writePages writes snapshots strictly in slice order (caller guarantees this
// is global dirty order), one block per page.
func (d *dataStore) writePages(snaps []pageSnapshot) error {
	blockSize := blockHeaderSize + d.pageSize
	buf := make([]byte, blockSize)
	for _, s := range snaps {
		hdr := buf[:blockHeaderSize]
		for i := range hdr {
			hdr[i] = 0
		}
		putUint32(hdr, blockOffMagic, frameMagic)
		putUint64(hdr, blockOffID, s.page.id)
		putUint64(hdr, blockOffLSN, s.lsn)
		crc := checksum(hdr[:blockOffCRC], s.data)
		putUint32(hdr, blockOffCRC, crc)
		copy(buf[blockHeaderSize:], s.data)
		if _, err := d.f.WriteAt(buf, d.pageOffset(s.page.id)); err != nil {
			return err
		}
	}
	return nil
}

// readPage reads page id into dst (must have page-size capacity). It returns
// (false, nil) when the block has never been written, and ErrTornPage when a
// block exists but its header or checksum indicates a torn write.
func (d *dataStore) readPage(id uint64, dst []byte) (bool, uint64, error) {
	block := make([]byte, blockHeaderSize+d.pageSize)
	n, err := d.f.ReadAt(block, d.pageOffset(id))
	if err == io.EOF && n == 0 {
		return false, 0, nil
	}
	if err != nil && err != io.EOF {
		return false, 0, err
	}
	if n < blockHeaderSize {
		return false, 0, nil
	}
	hdr := block[:blockHeaderSize]
	if uint32At(hdr, blockOffMagic) != frameMagic {
		return false, 0, nil
	}
	if uint64At(hdr, blockOffID) != id {
		return false, 0, ErrTornPage
	}
	lsn := uint64At(hdr, blockOffLSN)
	payload := block[blockHeaderSize:]
	if n < len(block) || checksum(hdr[:blockOffCRC], payload) != uint32At(hdr, blockOffCRC) {
		return false, 0, ErrTornPage
	}
	copy(dst, payload)
	return true, lsn, nil
}

// scanPages returns the LSN of every valid on-disk page (tolerating a torn
// final block) together with the maximum LSN seen.
func (d *dataStore) scanPages() (pageLSNs map[uint64]uint64, maxLSN uint64, err error) {
	info, err := d.f.Stat()
	if err != nil {
		return nil, 0, err
	}
	blockSize := int64(blockHeaderSize + d.pageSize)
	usable := info.Size() - superBlockSize
	if usable <= 0 {
		return map[uint64]uint64{}, 0, nil
	}
	count := int((usable + blockSize - 1) / blockSize)
	dst := make([]byte, d.pageSize)
	pageLSNs = make(map[uint64]uint64, count)
	for id := uint64(0); id < uint64(count); id++ {
		ok, lsn, perr := d.readPage(id, dst)
		if perr == ErrTornPage {
			continue
		}
		if perr != nil {
			return nil, 0, perr
		}
		if ok {
			pageLSNs[id] = lsn
			if lsn > maxLSN {
				maxLSN = lsn
			}
		}
	}
	return pageLSNs, maxLSN, nil
}

func (d *dataStore) sync() error { return d.f.Sync() }

func (d *dataStore) close() error {
	if err := d.f.Sync(); err != nil {
		_ = d.f.Close()
		return err
	}
	return d.f.Close()
}

type pageSizeMismatchError struct {
	stored, requested int
}

func (e pageSizeMismatchError) Error() string {
	return "pagecache: page size mismatch: stored=" + strconv.Itoa(e.stored) + " requested=" + strconv.Itoa(e.requested)
}

func errPageSizeMismatch(stored, requested int) error {
	return pageSizeMismatchError{stored: stored, requested: requested}
}
