package tarx

import (
	"path"
	"path/filepath"
	"strings"
)

// CleanArchivePath validates a POSIX tar member path. It rejects absolute
// paths and any explicit ".." component, including forms such as
// "../etc/passwd" and "a/../../b".
func CleanArchivePath(name string) (string, error) {
	if name == "" {
		return "", &PathError{Path: name, Reason: "empty path"}
	}
	if strings.ContainsRune(name, 0) {
		return "", &PathError{Path: name, Reason: "NUL byte"}
	}
	if strings.HasPrefix(name, "/") {
		return "", &PathError{Path: name, Reason: "absolute path"}
	}
	for _, component := range strings.Split(name, "/") {
		if component == ".." {
			return "", &PathError{Path: name, Reason: "parent directory traversal"}
		}
	}
	cleaned := path.Clean(name)
	if path.IsAbs(cleaned) || cleaned == ".." || strings.HasPrefix(cleaned, "../") {
		return "", &PathError{Path: name, Reason: "path escapes archive root"}
	}
	return cleaned, nil
}

// SafeJoin joins an archive name to root and verifies that the resulting
// operating-system path remains inside root.
func SafeJoin(root, name string) (string, error) {
	cleaned, err := CleanArchivePath(name)
	if err != nil {
		return "", err
	}
	absoluteRoot, err := filepath.Abs(root)
	if err != nil {
		return "", err
	}
	target := filepath.Join(absoluteRoot, filepath.FromSlash(cleaned))
	relative, err := filepath.Rel(absoluteRoot, target)
	if err != nil {
		return "", err
	}
	if relative == ".." || filepath.IsAbs(relative) || strings.HasPrefix(relative, ".."+string(filepath.Separator)) {
		return "", &PathError{Path: name, Reason: "resolved path is outside extraction root"}
	}
	return target, nil
}
