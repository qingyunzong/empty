// Package compilecache provides an importable, concurrency-safe persistent
// directory for distributed compilation-cache indexes.
//
// Each source-hash entry stores an artifact index and direct dependency keys
// such as changed header hashes. The cache maintains a reverse dependency
// graph. Invalidation of a header key traverses that graph and atomically
// removes every transitive downstream entry.
//
// Durability is implemented with checksummed, length-framed WAL records and
// atomic snapshots. Open replays the valid WAL prefix and truncates a torn or
// checksum-invalid tail, so SIGKILL during a write or directory update does
// not produce false hits, lost edges, or an unreadable directory.
//
// The default DurabilityProcess mode commits a complete WAL frame to the
// kernel before a mutation returns and is sufficient for process kills and
// restarts. Use WithDurability(DurabilityFSync) when power-loss durability
// is required.
package compilecache
