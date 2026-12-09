package expiryguard

import (
	"os"
	"path/filepath"
)

func filepathJoin(elements ...string) string {
	return filepath.Join(elements...)
}

func osMkdirAll(path string, perm os.FileMode) error {
	return os.MkdirAll(path, perm)
}
