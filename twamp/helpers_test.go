package twamp

import (
	"errors"
	"fmt"
	"io"
)

func fmtErrorf(format string, args ...any) error { return fmt.Errorf(format, args...) }

func isEOF(err error) bool { return errors.Is(err, io.EOF) }

func isReserved(err error) bool { return errors.Is(err, ErrReserved) }
