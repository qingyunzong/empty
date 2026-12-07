#pragma once

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <string>
#include <vector>

namespace su_test {

// Unique writable scratch directory. Prefers $TMPDIR (the task-provided
// private temp area) and falls back to the current working directory.
class TempDir {
public:
    TempDir() {
        const char* tmp = std::getenv("TMPDIR");
        const std::string base = (tmp != nullptr && *tmp != '\0')
                                     ? std::string(tmp)
                                     : std::string("/tmp");
        std::string pattern = base + "/su-unotify-XXXXXX";
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        char* created = ::mkdtemp(buffer.data());
        if (created == nullptr) {
            pattern = "./su-unotify-XXXXXX";
            buffer.assign(pattern.begin(), pattern.end());
            buffer.push_back('\0');
            created = ::mkdtemp(buffer.data());
        }
        if (created != nullptr) {
            dir_ = created;
        }
    }

    ~TempDir() = default;

    const std::string& path() const noexcept { return dir_; }
    bool valid() const noexcept { return !dir_.empty(); }
    std::string file(const std::string& name) const {
        return dir_ + "/" + name;
    }

private:
    std::string dir_;
};

// RAII pipe pair.
class Pipe {
public:
    Pipe() {
        int descriptors[2] = {-1, -1};
        if (::pipe(descriptors) == 0) {
            read_fd = descriptors[0];
            write_fd = descriptors[1];
        }
    }

    ~Pipe() {
        closeRead();
        closeWrite();
    }

    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;

    void closeRead() {
        if (read_fd >= 0) {
            ::close(read_fd);
            read_fd = -1;
        }
    }

    void closeWrite() {
        if (write_fd >= 0) {
            ::close(write_fd);
            write_fd = -1;
        }
    }

    int read_fd = -1;
    int write_fd = -1;
};

bool writeAll(int fd, const void* data, std::size_t length);

// Reads newline-delimited records from a pipe with a bounded poll timeout.
class LineReader {
public:
    explicit LineReader(int fd) noexcept : fd_(fd) {}

    // Returns false on timeout, EOF before a full record, or error. On EOF
    // with leftover buffered bytes those are returned as the final line.
    bool next(std::string& line, int timeout_ms);

private:
    int fd_;
    std::string buffer_;
};

void setNoNewPrivs();
void setSubreaper();

// Reap a direct child with a bounded wait. Returns true if the child was
// reaped; on timeout the child is SIGKILLed and reaped.
bool reapChild(pid_t pid, int timeout_ms, int& wait_status);

// Formatted line write to a pipe.
void writeLine(int fd, const char* format, ...)
    __attribute__((format(printf, 2, 3)));

} // namespace su_test
