package deletion

import (
	"encoding/binary"
	"os"
)

// osReadFile is a thin indirection kept separate so tests can reason about the
// exact read path used during recovery.
func osReadFile(name string) ([]byte, error) {
	return os.ReadFile(name)
}

func binaryWalMagic(data []byte) uint32 {
	if len(data) < 4 {
		return 0
	}
	return binary.BigEndian.Uint32(data[:4])
}

func binaryPutWalMagic(buf []byte, magic uint32) {
	binary.BigEndian.PutUint32(buf[:4], magic)
}

func binaryPutU32(buf []byte, v uint32) {
	binary.BigEndian.PutUint32(buf, v)
}

// syncDir fsyncs a directory so that a preceding rename is durable across a
// power cut. On Linux directory fsync is required for crash-safe replacement.
func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}
