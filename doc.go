// Package boundedhash implements weighted consistent hashing with bounded
// loads and fault-domain-aware replica placement for embeddable L7 proxies
// and cache routing layers.
//
// The package uses deterministic SHA-256-derived ring tokens, weighted virtual
// nodes, atomic in-flight counters, and clockwise overflow from a full physical
// node to the next node with admission capacity. Topology changes install
// immutable ring snapshots atomically.
package boundedhash
