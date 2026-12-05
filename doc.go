// Package traceclock detects clock skew in distributed traces and repairs
// causality violations with the smallest timestamp changes it can justify.
//
// The package accepts a trace assembled from unordered spans and optional
// RPC exchanges. It reconstructs a tolerant ChildOf/FollowsFrom DAG, estimates
// per-host clock offsets from the four RPC timestamps (client send/receive and
// server receive/send), and applies the offsets before enforcing causality.
//
// The offset convention used throughout the package is:
//
//	corrected = observed + offset
//
// Therefore a host whose clock is 20ms fast has an estimated offset of -20ms.
// For an RPC exchange, the correction of the server clock relative to the
// client clock must lie in the interval
//
//	[cs-sr, cr-ss]
//
// and its symmetric-delay midpoint is
//
//	((cs+cr) - (sr+ss)) / 2.
//
// All public types use only the Go standard library.
package traceclock
