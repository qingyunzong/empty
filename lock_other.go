//go:build !(aix || darwin || dragonfly || freebsd || linux || netbsd || openbsd || solaris)

package taskstate

func lockFile(uintptr) error   { return nil }
func unlockFile(uintptr) error { return nil }
