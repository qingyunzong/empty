package spicestream

import "fmt"

type MessageValidator interface {
	ValidateMessage(channel ChannelType, direction Direction, messageType uint16) error
}

type MessageValidatorFunc func(channel ChannelType, direction Direction, messageType uint16) error

func (f MessageValidatorFunc) ValidateMessage(channel ChannelType, direction Direction, messageType uint16) error {
	return f(channel, direction, messageType)
}

type PermissiveValidator struct{}

func (PermissiveValidator) ValidateMessage(ChannelType, Direction, uint16) error {
	return nil
}

type CodeRange struct {
	Low  uint16
	High uint16
}

func (r CodeRange) Contains(value uint16) bool {
	return value >= r.Low && value <= r.High
}

type BuiltinValidator struct{}

var DefaultMessageValidator MessageValidator = BuiltinValidator{}

func (BuiltinValidator) ValidateMessage(channel ChannelType, direction Direction, messageType uint16) error {
	if messageType == 0 {
		return fmt.Errorf("%w: message type is zero", ErrMessageMismatch)
	}
	if channel == ChannelUnspecified {
		return nil
	}
	if !channel.Known() {
		return fmt.Errorf("%w: unknown channel type %d", ErrMessageMismatch, uint32(channel))
	}

	for _, r := range acceptedCodeRanges(channel) {
		if r.Contains(messageType) {
			return nil
		}
	}
	return fmt.Errorf("%w: channel=%s direction=%s code=%d is outside the known SPICE code ranges",
		ErrMessageMismatch, channel, direction, messageType)
}

func acceptedCodeRanges(channel ChannelType) []CodeRange {
	switch channel {
	case ChannelDisplay:
		return []CodeRange{
			{Low: 1, High: 100},
			{Low: 101, High: 126},
			{Low: 302, High: 399},
		}
	default:
		return []CodeRange{
			{Low: 1, High: 100},
			{Low: 101, High: 200},
		}
	}
}
