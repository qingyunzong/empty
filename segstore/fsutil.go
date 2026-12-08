package segstore

import (
	"io"
	"os"
	"path/filepath"
	"sync/atomic"
)

// tempCounter makes temp file names unique even when the same logical name
// is retried after a simulated crash, so Create never races against a
// leftover temp file from a previous attempt.
var tempCounter uint64

func uniqueTemp(dir, base string) string {
	n := atomic.AddUint64(&tempCounter, 1)
	return filepath.Join(dir, base+".tmp."+itoa(n)+"."+itoa(uint64(os.Getpid())))
}

func itoa(n uint64) string {
	if n == 0 {
		return "0"
	}
	var buf [20]byte
	i := len(buf)
	for n > 0 {
		i--
		buf[i] = byte('0' + n%10)
		n /= 10
	}
	return string(buf[i:])
}

// fsyncDir opens a directory and fsyncs it so that a prior rename or
// unlink is persisted. It is a no-op on platforms without directory fsync
// support; all supported Linux kernels support it.
func fsyncDir(dir string) error {
	f, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer f.Close()
	return f.Sync()
}

// writeAtomic writes data to dir/base via a temp file, fsyncs it, renames
// it to dst and fsyncs the directory. The optional hook is invoked after
// the temp file is fsynced but before the rename, allowing fault injection
// of a crash that leaves a temp file behind.
func writeAtomic(dir, base string, data []byte, hook func() error) error {
	tmp := uniqueTemp(dir, base)
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return err
	}
	if _, err := f.Write(data); err != nil {
		f.Close()
		os.Remove(tmp)
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		os.Remove(tmp)
		return err
	}
	if hook != nil {
		if err := hook(); err != nil {
			f.Close()
			if err != ErrSimulatedCrash {
				os.Remove(tmp)
			}
			return err
		}
	}
	if err := f.Close(); err != nil {
		os.Remove(tmp)
		return err
	}
	dst := filepath.Join(dir, base)
	if err := os.Rename(tmp, dst); err != nil {
		os.Remove(tmp)
		return err
	}
	return fsyncDir(dir)
}

// copyFile copies a regular file into dst with an fsync before close.
func copyFile(src, dst string, perm os.FileMode) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, perm)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		out.Close()
		os.Remove(dst)
		return err
	}
	if err := out.Sync(); err != nil {
		out.Close()
		os.Remove(dst)
		return err
	}
	return out.Close()
}
