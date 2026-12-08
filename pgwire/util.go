package pgwire

import "fmt"

const maxInt32 = 1<<31 - 1

type frameError struct {
	cause error
	msg   string
}

func errf(format string, args ...any) error {
	return frameError{msg: fmt.Sprintf(format, args...)}
}

func (e frameError) Error() string { return e.msg }

func (e frameError) Unwrap() error { return e.cause }

func (e frameError) Is(target error) bool { return e.cause == target }

// join pairs a sentinel cause with a descriptive message.
func join(cause error, format string, args ...any) error {
	return frameError{cause: cause, msg: fmt.Sprintf(format, args...)}
}
