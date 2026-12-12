#pragma once

#include "segdir_internal.hpp"

#include <functional>
#include <string>

namespace segdir::detail {

// Append-only, crash-safe write-ahead log split into numbered generations.
//
// Every frame is header + payload, with a CRC over the payload. A torn tail
// (partial header, length overrun or CRC mismatch) is detected during replay
// and simply discarded: it is by definition a write that was never fsynced.
class Wal {
public:
    using ReplayFn = std::function<void(uint64_t wal_seq,
                                        std::span<const uint8_t> payload)>;

    // Replays every wal-<seq> file in sequence order, stopping each file at
    // its first invalid/torn frame.
    static void replay(const std::string& dir, const ReplayFn& fn);

    // Truncates every wal file to its last fully valid frame so the active
    // generation can keep appending safely. Returns the highest wal sequence
    // present (or 0 when no wal file exists).
    static uint64_t repairTornTails(const std::string& dir);

    static std::string fileName(uint64_t seq);

    // Opens wal-<seq>, creating it if missing.
    Wal(const std::string& dir, uint64_t seq, bool sync_directory);
    ~Wal();

    Wal(const Wal&) = delete;
    Wal& operator=(const Wal&) = delete;

    uint64_t sequence() const noexcept { return seq_; }
    uint64_t bytes() const noexcept { return bytes_; }

    // Appends one framed record. Does not fsync; call flush().
    void append(std::span<const uint8_t> payload);

    // Durably flushes buffered writes.
    void flush(bool sync);

    // Closes the current file and opens the next generation. The new file's
    // directory entry is fsynced so the rotation itself is crash-safe.
    void rotate(uint64_t new_seq);

    void close() noexcept;

private:
    void openFile(uint64_t seq);

    std::string dir_;
    bool sync_directory_;
    uint64_t seq_ = 0;
    int fd_ = -1;
    uint64_t bytes_ = 0;
};

} // namespace segdir::detail
