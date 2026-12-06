// Package pfc implements a lossless-Ethernet forwarding-plane simulation of
// IEEE 802.1Qbb priority-based flow control (PFC) and IEEE 802.1Qaz enhanced
// transmission selection (ETS).
//
// The package is standard-library only and is split into independent pieces:
//
//   - PFCFrame and MarshalPFC/ParsePFC implement the strict 64-octet PFC MAC
//     Control frame, including the class enable vector, eight big-endian
//     pause-time fields, zero padding, and the Ethernet FCS.
//   - Buffer implements one traffic class ingress queue with XOFF/XON
//     watermarks and a dedicated headroom region for in-flight frames.
//   - PauseBank and PauseReceiver implement independent per-class pause
//     countdown timers, periodic-refresh semantics, and PFC watchdog recovery.
//   - ETS implements strict-priority selection plus a validated 100%
//     bandwidth-group DRR scheduler.
//   - Fabric is a deterministic discrete-event simulator that connects ports
//     and exercises PFC propagation, pause timers, refresh frames, and
//     watchdog recovery end to end.
//
// All times are time.Duration values. Pause quanta are converted using
// 512 bit times at the configured link rate. A pause duration is rounded up to
// the next nanosecond so a receiver never resumes early because of rounding.
package pfc
