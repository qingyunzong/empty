#include "manifest_kernel/fs.hpp"

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include <utility>

#include "manifest_kernel/error.hpp"

namespace mk::fsutil {

namespace {

class FdGuard {
public:
    explicit FdGuard(int fd) : fd_(fd) {}
    ~FdGuard() {
        if (fd_ >= 0) ::close(fd_);
    }
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
    int release() noexcept {
        const int released = fd_;
        fd_ = -1;
        return released;
    }

private:
    int fd_;
};

void write_all_fd(int fd, std::span<const std::uint8_t> data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t written = ::write(fd, data.data() + offset, data.size() - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            throw make_io_error("write durable file", errno);
        }
        offset += static_cast<std::size_t>(written);
    }
}

}  // namespace

Bytes read_file(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw make_io_error("open " + path.string(), errno);
    FdGuard guard(fd);

    struct stat status {};
    if (::fstat(fd, &status) != 0) {
        throw make_io_error("fstat " + path.string(), errno);
    }

    Bytes result;
    if (status.st_size > 0) result.resize(static_cast<std::size_t>(status.st_size));
    std::size_t offset = 0;
    while (offset < result.size()) {
        const ssize_t read_count =
            ::read(fd, result.data() + offset, result.size() - offset);
        if (read_count < 0) {
            if (errno == EINTR) continue;
            throw make_io_error("read " + path.string(), errno);
        }
        if (read_count == 0) break;
        offset += static_cast<std::size_t>(read_count);
    }
    result.resize(offset);
    return result;
}

void write_file_atomic(const std::filesystem::path& target,
                       std::span<const std::uint8_t> data,
                       const AtomicWriteFaults& faults) {
    std::filesystem::path parent = target.parent_path();
    if (parent.empty()) parent = ".";

    const std::string pattern =
        (parent / (target.filename().string() + ".tmp.XXXXXX")).string();
    std::vector<char> temp_name(pattern.begin(), pattern.end());
    temp_name.push_back('\0');

    const int fd = ::mkstemp(temp_name.data());
    if (fd < 0) throw make_io_error("create temporary file for " + target.string(), errno);
    FdGuard guard(fd);
    const std::string temp_path(temp_name.data());
    bool renamed = false;

    try {
        if (::fchmod(fd, 0644) != 0) {
            throw make_io_error("chmod temporary file " + temp_path, errno);
        }
        write_all_fd(fd, data);
        if (::fsync(fd) != 0) {
            throw make_io_error("fsync temporary file " + temp_path, errno);
        }
        fault_check(faults.after_temp_fsynced, target.string());

        if (::close(guard.release()) != 0) {
            throw make_io_error("close temporary file " + temp_path, errno);
        }

        fault_check(faults.before_rename, target.string());
        if (::rename(temp_path.c_str(), target.c_str()) != 0) {
            throw make_io_error("atomic rename " + temp_path + " -> " + target.string(), errno);
        }
        renamed = true;
        fault_check(faults.after_rename, target.string());

        fsync_directory(parent);
        fault_check(faults.after_directory_fsync, target.string());
    } catch (...) {
        if (!renamed) ::unlink(temp_path.c_str());
        throw;
    }
}

void append_file_durable(const std::filesystem::path& path,
                         std::span<const std::uint8_t> data) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | O_APPEND | O_CREAT, 0644);
    if (fd < 0) throw make_io_error("open append " + path.string(), errno);
    FdGuard guard(fd);
    write_all_fd(fd, data);
    if (::fsync(fd) != 0) {
        throw make_io_error("fsync append " + path.string(), errno);
    }
    if (::close(guard.release()) != 0) {
        throw make_io_error("close append " + path.string(), errno);
    }
}

void fsync_file(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw make_io_error("open fsync " + path.string(), errno);
    FdGuard guard(fd);
    if (::fsync(fd) != 0) throw make_io_error("fsync " + path.string(), errno);
}

void fsync_directory(const std::filesystem::path& directory) {
    const std::filesystem::path target = directory.empty() ? std::filesystem::path(".") : directory;
    const int fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) throw make_io_error("open directory fsync " + target.string(), errno);
    FdGuard guard(fd);
    if (::fsync(fd) != 0) throw make_io_error("fsync directory " + target.string(), errno);
}

void remove_file_durable(const std::filesystem::path& path,
                         FaultPoint before_remove,
                         FaultPoint after_remove) {
    fault_check(before_remove, path.string());
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
        throw make_io_error("unlink " + path.string(), errno);
    }
    std::filesystem::path parent = path.parent_path();
    if (parent.empty()) parent = ".";
    fsync_directory(parent);
    fault_check(after_remove, path.string());
}

bool exists(const std::filesystem::path& path) {
    std::error_code error;
    return std::filesystem::exists(path, error);
}

std::uintmax_t file_size(const std::filesystem::path& path) {
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error) throw make_io_error("file_size " + path.string(), error.value());
    return size;
}

}  // namespace mk::fsutil
