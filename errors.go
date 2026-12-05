package boundedhash

import "errors"

// Sentinel errors returned by the router. Callers can use errors.Is to detect
// the failure class without matching error strings.
var (
	ErrInvalidConfig            = errors.New("boundedhash: invalid configuration")
	ErrNodeExists               = errors.New("boundedhash: node already exists")
	ErrNodeNotFound             = errors.New("boundedhash: node not found")
	ErrNoNodes                  = errors.New("boundedhash: ring has no active nodes")
	ErrNoAvailableNode          = errors.New("boundedhash: no node has available bounded capacity")
	ErrInvalidReplicaCount      = errors.New("boundedhash: invalid replica count")
	ErrInsufficientFaultDomains = errors.New("boundedhash: insufficient distinct fault domains")
)
