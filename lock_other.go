//go:build !(linux || darwin || freebsd || netbsd || openbsd || dragonfly || solaris || aix)

package delayidx

type fileLock struct{}

func acquireDirLock(dir string) (*fileLock, error) { return &fileLock{}, nil }

func (l *fileLock) release() error { return nil }
