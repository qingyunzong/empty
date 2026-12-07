// Package chaosguard provides deterministic safety guardrails and automatic
// circuit-breaking primitives for chaos-engineering orchestration.
//
// The package depends only on the Go standard library and combines three
// cooperating mechanisms:
//
//   - Blast-radius admission control on a directed, weighted service
//     dependency topology, including per-plan and global union budgets and
//     protected core-link blacklists.
//   - Three-stage steady-state probe evaluation (PreCheck, ContinuousCheck,
//     PostCheck) driven by a virtual clock for latency percentile, error-rate
//     and throughput-floor assertions.
//   - An irreversible emergency-halt state machine that emits deterministic
//     reverse-order rollback instructions, locks a cooldown window and
//     rejects late telemetry so a terminal halt can never be undone.
package chaosguard
