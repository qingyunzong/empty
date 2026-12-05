//go:build windows

package tarx

import "os"

func fillFileOwnership(_ *Header, _ os.FileInfo) {}
