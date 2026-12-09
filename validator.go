package openvpnframe

// Validator is the end-to-end validation pipeline used by the detection
// engine: strict structural decode -> mandatory HMAC tail boundary -> replay
// window update. The replay window is touched ONLY after the frame has passed
// every structural and authentication-boundary check, so a truncated HMAC
// tail can neither be parsed as a valid frame nor advance replay state.
type Validator struct {
	// AuthTailLength is the expected fixed HMAC tail length (0 disables the
	// tail requirement).
	AuthTailLength int
	// PermissiveOpcode allows unknown opcodes through Decode as KindUnknown.
	PermissiveOpcode bool
	// Replay, when non-nil, enforces the outer Packet-ID replay window for
	// KindControl frames.
	Replay *ReplayWindow
}

// Validate decodes buf and applies the configured policy. On a structural or
// auth-tail failure it returns nil and the error without touching Replay. On a
// replay rejection it returns the decoded frame together with an error
// wrapping ErrReplay so callers can still inspect the header.
func (v *Validator) Validate(buf []byte) (*Frame, error) {
	cfg := decodeConfig{authLen: v.AuthTailLength, permissive: v.PermissiveOpcode}
	frame := &Frame{}
	if err := decodeIntoConfig(buf, frame, cfg); err != nil {
		return nil, err
	}

	if v.Replay != nil && frame.Kind == KindControl {
		if !v.Replay.Accept(frame.Sequence) {
			return frame, boundaryError(ErrReplay, "replay-window",
				frame.HeaderEnd, 0, 0)
		}
	}
	return frame, nil
}

// ValidateControl is a convenience wrapper for the common engine setup:
// strict control parsing, optional auth-tail length and optional replay
// window (nil disables replay enforcement).
func ValidateControl(buf []byte, authTailLength int, replay *ReplayWindow) (*Frame, error) {
	v := &Validator{AuthTailLength: authTailLength, Replay: replay}
	return v.Validate(buf)
}
