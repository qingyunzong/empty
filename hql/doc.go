// Package hql implements a hierarchical token-bucket quota lease system
// for large API gateway clusters. It is built only on the Go standard
// library and is split into an embeddable data-plane cache and a
// control-plane lease issuer.
//
// # Hierarchical quota model
//
// Tree models a Global -> Tenant -> Service -> Route hierarchy. Every
// request traverses its leaf-to-root path and is charged against every
// node on that path:

//   - Hard nodes (the root and any node with Borrowable=false) enforce
//     absolute ceilings. A hard node must cover the full request cost or
//     the entire multi-level deduction is rolled back atomically, so a
//     refusal never leaks tokens reserved at lower levels.
//   - Borrowable nodes spend their own idle tokens and, when empty, the
//     deficit is paid by the next ancestor. A hot route can therefore
//     preempt idle sibling quota while no ancestor hard cap is ever
//     exceeded.
//
// Buckets are virtual: state is lazily evaluated against a monotonic
// nanosecond clock and every bucket carries its own narrow mutex, so
// contention scales with hot paths rather than global throughput.
//
// # Batch leases with TTL
//
// ControlPlane issues leases: batches of tokens deducted from the path
// buckets and valid until an absolute deadline. DataPlane caches one
// lease locally and serves requests without per-request RTT:
//
//   - A RateEstimator (EWMA) tracks local tokens/second and a second EWMA
//     tracks control-plane RTT; planRequest sizes each batch to cover
//     projected demand over a cover window plus one RTT safety margin.
//   - Every lease carries an ExpireAt and an earlier LocalExpireAt. The
//     difference is the configured clock-skew guard, so a data plane
//     stops spending before the control plane considers the lease dead;
//     unspent tokens can never create cross-window bursts.
//   - ReturnEarly / Close give back unused leases on traffic collapse or
//     graceful shutdown; ReapExpired (or the background reaper) reclaims
//     tokens from leases that simply time out, clamped at bucket burst.
//
// # Fairness for weighted requests
//
// FairScheduler combines start-time fair queueing with token-bucket
// reservations: high-cost requests reserve a future slot instead of
// repeatedly draining the bucket, small requests retain earlier virtual
// time and overtake when ready, and requests whose reservation exceeds
// their deadline are degraded rather than blocking the queue.
//
// All time-dependent logic accepts a Clock; SystemClock is used in
// production and FakeClock makes every expiry/refill behavior
// deterministically testable.
package hql
