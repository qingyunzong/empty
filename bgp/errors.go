package bgp

import (
	"errors"
	"fmt"
	"strings"
)

// Action describes the RFC 7606 handling required for a protocol error.
type Action uint8

const (
	// ActionUnspecified means no error action was classified.
	ActionUnspecified Action = 0
	// ActionDiscardAttribute discards only the offending attribute.
	ActionDiscardAttribute Action = 1
	// ActionTreatAsWithdraw withdraws all routes carried by the UPDATE.
	ActionTreatAsWithdraw Action = 2
	// ActionAFISAFIDisable disables one AFI/SAFI on the session.
	ActionAFISAFIDisable Action = 3
	// ActionSessionReset sends a NOTIFICATION and terminates the session.
	ActionSessionReset Action = 4
)

// String returns the stable RFC 7606 action name.
func (a Action) String() string {
	switch a {
	case ActionDiscardAttribute:
		return "attribute-discard"
	case ActionTreatAsWithdraw:
		return "treat-as-withdraw"
	case ActionAFISAFIDisable:
		return "afi-safi-disable"
	case ActionSessionReset:
		return "session-reset"
	default:
		return "unspecified"
	}
}

// rank orders actions by severity.  A stronger error overrides weaker ones
// when one UPDATE contains several malformed elements.
func (a Action) rank() int { return int(a) }

// BGPError is a classified BGP protocol error.  Code and Subcode use the
// RFC 4271 NOTIFICATION registries.  Action is the revised RFC 7606
// handling for UPDATE errors.
type BGPError struct {
	// MessageType is the BGP message type being decoded (1 OPEN, 2 UPDATE...).
	MessageType uint8
	// ErrorCode is the RFC 4271 NOTIFICATION error code.
	ErrorCode uint8
	// Subcode is the RFC 4271/RFC 7606 error subcode.
	Subcode uint8
	// AttributeType identifies a path attribute when applicable.
	AttributeType uint8
	// Action is the required local handling action.
	Action Action
	// Offset is the zero-based offset in the complete BGP PDU where the
	// error was detected, when known.
	Offset int
	// Reason is a human-readable diagnostic.
	Reason string
	// Data is optional NOTIFICATION Data, usually the erroneous TLV.
	Data []byte
	// Causes contains all aggregated errors for a multi-error UPDATE.
	Causes []*BGPError
	// Err wraps an underlying I/O or bounds error.
	Err error
}

func (e *BGPError) Error() string {
	var b strings.Builder
	fmt.Fprintf(&b, "bgp %s error code=%d subcode=%d action=%s",
		messageTypeName(e.MessageType), e.ErrorCode, e.Subcode, e.Action)
	if e.AttributeType != 0 {
		fmt.Fprintf(&b, " attribute=%d", e.AttributeType)
	}
	if e.Offset >= 0 {
		fmt.Fprintf(&b, " offset=%d", e.Offset)
	}
	if e.Reason != "" {
		b.WriteString(": ")
		b.WriteString(e.Reason)
	}
	if e.Err != nil {
		fmt.Fprintf(&b, " (%v)", e.Err)
	}
	if len(e.Causes) > 1 {
		fmt.Fprintf(&b, " [%d classified errors]", len(e.Causes))
	}
	return b.String()
}

// Unwrap returns the underlying error, if any.
func (e *BGPError) Unwrap() error { return e.Err }

// Is reports whether target is the same classified error value.
func (e *BGPError) Is(target error) bool {
	var other *BGPError
	if errors.As(target, &other) {
		return e.ErrorCode == other.ErrorCode && e.Subcode == other.Subcode &&
			e.AttributeType == other.AttributeType && e.Action == other.Action
	}
	return false
}

// ClassifyError returns the RFC 7606 action attached to err.  An
// unclassified error is conservatively treated as a session reset.
func ClassifyError(err error) Action {
	var bgpErr *BGPError
	if errors.As(err, &bgpErr) && bgpErr.Action != ActionUnspecified {
		return bgpErr.Action
	}
	return ActionSessionReset
}

// IsTreatAsWithdraw reports whether err requires RFC 7606 treat-as-withdraw.
func IsTreatAsWithdraw(err error) bool {
	return ClassifyError(err) == ActionTreatAsWithdraw
}

// IsSessionReset reports whether err requires a NOTIFICATION and reset.
func IsSessionReset(err error) bool {
	return ClassifyError(err) == ActionSessionReset
}

// NotificationWire builds the RFC 4271 NOTIFICATION PDU for a reset-class
// error.  Treat-as-withdraw errors must not produce a NOTIFICATION.
func (e *BGPError) NotificationWire() ([]byte, error) {
	if e == nil {
		return nil, errors.New("bgp: cannot encode nil BGPError")
	}
	return EncodeNotification(e.ErrorCode, e.Subcode, e.Data)
}

func messageTypeName(t uint8) string {
	switch t {
	case TypeOpen:
		return "OPEN"
	case TypeUpdate:
		return "UPDATE"
	case TypeNotification:
		return "NOTIFICATION"
	case TypeKeepalive:
		return "KEEPALIVE"
	default:
		return fmt.Sprintf("message-type-%d", t)
	}
}

func protocolError(messageType, code, subcode uint8, action Action, reason string) *BGPError {
	return &BGPError{
		MessageType: messageType,
		ErrorCode:   code,
		Subcode:     subcode,
		Action:      action,
		Offset:      -1,
		Reason:      reason,
	}
}

func headerError(subcode uint8, reason string) *BGPError {
	e := protocolError(0, ErrorCodeHeader, subcode, ActionSessionReset, reason)
	return e
}

func openError(subcode uint8, reason string) *BGPError {
	return protocolError(TypeOpen, ErrorCodeOpen, subcode, ActionSessionReset, reason)
}

func updateError(subcode, attrType uint8, action Action, reason string) *BGPError {
	e := protocolError(TypeUpdate, ErrorCodeUpdate, subcode, action, reason)
	e.AttributeType = attrType
	return e
}

// mergeErrors returns the strongest classified error.  The returned error
// retains every cause so callers and tests can inspect individual faults.
func mergeErrors(errs []*BGPError) *BGPError {
	if len(errs) == 0 {
		return nil
	}
	strongest := errs[0]
	for _, candidate := range errs[1:] {
		if candidate.Action.rank() > strongest.Action.rank() {
			strongest = candidate
		}
	}
	merged := *strongest
	merged.Causes = append([]*BGPError(nil), errs...)
	if len(errs) > 1 && merged.Reason != "" {
		merged.Reason += fmt.Sprintf("; %d malformed condition(s) total", len(errs))
	}
	return &merged
}
