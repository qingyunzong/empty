//go:build !windows

package tarx

import (
	"os"
	"syscall"
)

func fillFileOwnership(header *Header, info os.FileInfo) {
	if stat, ok := info.Sys().(*syscall.Stat_t); ok {
		header.UID = int(stat.Uid)
		header.GID = int(stat.Gid)
	}
}
