// Package rpcbalancer implements a dependency-free Go client-side load
// balancing core inspired by gRPC ClientConn and Subchannel semantics.
//
// Each Address is represented by a Subchannel with the five lifecycle states
// IDLE, CONNECTING, READY, TRANSIENT_FAILURE, and SHUTDOWN. A connection that
// reaches transport READY can optionally implement HealthWatcher to run a
// Health Check Watch. The externally visible state is overlaid as follows:
//
//   - transport READY + HealthServing      -> READY
//   - transport READY + HealthNotServing    -> TRANSIENT_FAILURE
//   - transport READY + HealthUnknown      -> CONNECTING while watch starts
//   - all other transport states           -> the same lifecycle state
//
// NewClientConn selects RoundRobin by default or PickFirst with
// WithPickFirst. UpdateAddresses reconciles the address list: live common
// Subchannels and connections are retained, while removed addresses receive
// GracefulShutdown and drain active Pick leases before closing.
//
// Pick returns a *PickResult containing the selected Conn. Callers must call
// Release after the RPC completes so graceful shutdown can distinguish
// in-flight work from idle connections.
package rpcbalancer
