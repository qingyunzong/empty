#pragma once

// atomwal - embeddable C++20 atomic WriteBatch WAL codec and strict
// truncation recovery kernel.
//
// Public surface:
//   atomwal::WriteBatch / Entry / Op   multi-key composite batch model
//   atomwal::crc32c                    dual-segment CRC32C checksum engine
//   atomwal::BatchHeader / build_record / validate_header_bytes
//                                      on-disk record framing + dual checksums
//   atomwal::ILogStorage / MemoryStorage / PosixFileStorage
//                                      pluggable durable media
//   atomwal::BatchSink / KvStore       state machine contract + reference KV
//   atomwal::WalWriter                 atomic framed append + per-batch fsync
//   atomwal::recover_log / recover_file strict scan + truncate + replay
//   atomwal::fault::*                  crash / bit-flip injection utilities

#include "batch.hpp"
#include "crc32c.hpp"
#include "fault_injection.hpp"
#include "record.hpp"
#include "recovery.hpp"
#include "result.hpp"
#include "sink.hpp"
#include "storage.hpp"
#include "writer.hpp"
