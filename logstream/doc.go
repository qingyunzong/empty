// Package logstream provides a standard-library-only log stream buffer,
// deterministic label fingerprint, chunk cutting/flush state machine, and
// streaming multi-stream merge query implementation.
//
// Each distinct label set is identified by a deterministic 64-bit FNV-1a
// fingerprint. A Stream keeps one ordered active ChunkHead plus immutable,
// gzip-compressed Chunks registered with an ObjectStore. Writes enforce an
// out-of-order window, a sealed-watermark lower bound, per-stream byte/line
// rate limits, and an engine-wide raw-byte quota. Heads are cut by target
// compressed size, maximum event-time span, or idle wall time.
//
// Queries merge the active head and all overlapping sealed chunks from every
// matching stream with a heap-based k-way iterator. Forward returns oldest to
// newest; Backward returns newest to oldest. Time bounds are inclusive, and
// records with the same stream fingerprint, timestamp, and line are
// deduplicated unless DisableDedupe is set.
//
// Typical usage:
//
//	engine, err := logstream.NewEngine(logstream.Config{
//		MaxUnorderedWindow:      5 * time.Minute,
//		MaxChunkCompressedBytes: 1 << 20,
//		MaxChunkAge:             time.Hour,
//		ChunkIdlePeriod:         5 * time.Minute,
//	})
//	if err != nil {
//		log.Fatal(err)
//	}
//	labels := logstream.Labels{"app": "api", "env": "prod"}
//	_, err = engine.Append(labels, logstream.Entry{
//		Timestamp: time.Now(),
//		Line:      "request completed",
//	})
//	if err != nil {
//		log.Fatal(err)
//	}
//	iterator, err := engine.QueryLabels(labels, logstream.QueryOptions{
//		Direction: logstream.Forward,
//		Limit:     1000,
//	})
//	if err != nil {
//		log.Fatal(err)
//	}
//	defer iterator.Close()
//	for iterator.Next() {
//		entry := iterator.Entry()
//		fmt.Println(entry.Timestamp.Format(time.RFC3339Nano), entry.Line)
//	}
package logstream
