package frame

import "sync"

// Role identifies which side of the HEL/ACK exchange the local proxy endpoint
// plays for one TCP connection.
type Role int

const (
	// RoleClient means the local endpoint sent HEL and received ACK.
	RoleClient Role = iota
	// RoleServer means the local endpoint received HEL and sent ACK.
	RoleServer
)

// Negotiation records the Hello/Acknowledge buffer negotiation for one
// connection and derives the per-direction inbound frame cap.
type Negotiation struct {
	mu    sync.Mutex
	role  Role
	hello *HelloBody
	ack   *AckBody
}

// NewNegotiation creates a negotiation tracker for the given role.
func NewNegotiation(role Role) *Negotiation {
	return &Negotiation{role: role}
}

// ApplyHello records the decoded HEL body.
func (n *Negotiation) ApplyHello(h HelloBody) {
	n.mu.Lock()
	defer n.mu.Unlock()
	hcp := h
	n.hello = &hcp
}

// ApplyAck records the decoded ACK body.
func (n *Negotiation) ApplyAck(a AckBody) {
	n.mu.Lock()
	defer n.mu.Unlock()
	acp := a
	n.ack = &acp
}

// Hello returns the recorded Hello, if any.
func (n *Negotiation) Hello() (HelloBody, bool) {
	n.mu.Lock()
	defer n.mu.Unlock()
	if n.hello == nil {
		return HelloBody{}, false
	}
	return *n.hello, true
}

// Ack returns the recorded Acknowledge, if any.
func (n *Negotiation) Ack() (AckBody, bool) {
	n.mu.Lock()
	defer n.mu.Unlock()
	if n.ack == nil {
		return AckBody{}, false
	}
	return *n.ack, true
}

// InboundFrameLimit returns the maximum MessageSize the peer may send on this
// connection. It is the minimum of the local advertised receive buffer and
// the peer's advertised send buffer:
//
//	server role: min(ACK.ReceiveBufferSize, HEL.SendBufferSize)
//	client role: min(HEL.ReceiveBufferSize, ACK.SendBufferSize)
//
// It returns 0 until the exchange provides both sides of the pair.
func (n *Negotiation) InboundFrameLimit() uint32 {
	n.mu.Lock()
	defer n.mu.Unlock()

	switch n.role {
	case RoleServer:
		if n.ack == nil || n.hello == nil {
			return 0
		}
		return minPositive(n.ack.ReceiveBufferSize, n.hello.SendBufferSize)
	case RoleClient:
		if n.hello == nil || n.ack == nil {
			return 0
		}
		return minPositive(n.hello.ReceiveBufferSize, n.ack.SendBufferSize)
	default:
		return 0
	}
}

// ApplyToLimits returns base with MaxFrameSize set to the negotiated inbound
// limit when negotiation has completed. Unchanged otherwise.
func (n *Negotiation) ApplyToLimits(base Limits) Limits {
	if cap := n.InboundFrameLimit(); cap > 0 {
		base.MaxFrameSize = cap
	}
	return base
}

// NegotiationIssue is a conformance observation from Validate. Severity is
// "error" for normative cross-field violations and "warning" for minimum-size
// guidance that depends on the security policy.
type NegotiationIssue struct {
	Code     string
	Severity string
	Detail   string
}

// Validate checks the normative HEL/ACK consistency rules that a strict proxy
// may want to enforce before forwarding traffic.
func (n *Negotiation) Validate() []NegotiationIssue {
	n.mu.Lock()
	defer n.mu.Unlock()

	var issues []NegotiationIssue
	if n.hello == nil {
		issues = append(issues, NegotiationIssue{Code: "missing-hello", Severity: "error", Detail: "no HEL frame recorded"})
		return issues
	}
	h := n.hello
	if h.ReceiveBufferSize < MinBufferSizeECC {
		issues = append(issues, NegotiationIssue{Code: "hello-recv-buffer-too-small", Severity: "error",
			Detail: "HEL.ReceiveBufferSize is below the absolute 1024-byte floor"})
	} else if h.ReceiveBufferSize < MinBufferSizeRSA {
		issues = append(issues, NegotiationIssue{Code: "hello-recv-buffer-below-rsa-min", Severity: "warning",
			Detail: "HEL.ReceiveBufferSize < 8192; acceptable only with an ECC SecurityPolicy"})
	}
	if h.SendBufferSize < MinBufferSizeECC {
		issues = append(issues, NegotiationIssue{Code: "hello-send-buffer-too-small", Severity: "error",
			Detail: "HEL.SendBufferSize is below the absolute 1024-byte floor"})
	} else if h.SendBufferSize < MinBufferSizeRSA {
		issues = append(issues, NegotiationIssue{Code: "hello-send-buffer-below-rsa-min", Severity: "warning",
			Detail: "HEL.SendBufferSize < 8192; acceptable only with an ECC SecurityPolicy"})
	}

	if n.ack == nil {
		issues = append(issues, NegotiationIssue{Code: "missing-ack", Severity: "warning", Detail: "no ACK frame recorded yet"})
		return issues
	}
	a := n.ack
	if a.ReceiveBufferSize > h.SendBufferSize {
		issues = append(issues, NegotiationIssue{Code: "ack-recv-exceeds-hello-send", Severity: "error",
			Detail: "ACK.ReceiveBufferSize shall not be larger than HEL.SendBufferSize"})
	}
	if a.SendBufferSize > h.ReceiveBufferSize {
		issues = append(issues, NegotiationIssue{Code: "ack-send-exceeds-hello-recv", Severity: "error",
			Detail: "ACK.SendBufferSize shall not be larger than HEL.ReceiveBufferSize"})
	}
	if a.ProtocolVersion > h.ProtocolVersion {
		issues = append(issues, NegotiationIssue{Code: "ack-version-too-high", Severity: "error",
			Detail: "ACK.ProtocolVersion shall be less than or equal to HEL.ProtocolVersion"})
	}
	if a.ReceiveBufferSize < MinBufferSizeECC || a.SendBufferSize < MinBufferSizeECC {
		issues = append(issues, NegotiationIssue{Code: "ack-buffer-too-small", Severity: "error",
			Detail: "ACK buffer size is below the absolute 1024-byte floor"})
	}
	return issues
}

func minPositive(a, b uint32) uint32 {
	if a == 0 {
		return b
	}
	if b == 0 {
		return a
	}
	if a < b {
		return a
	}
	return b
}
