#ifndef LTO_ARCHIVE_ERRORS_HPP
#define LTO_ARCHIVE_ERRORS_HPP

#include <stdexcept>
#include <string>

namespace lto_archive {

class LtoArchiveError : public std::runtime_error {
public:
    explicit LtoArchiveError(const std::string& message)
        : std::runtime_error(message) {}

    explicit LtoArchiveError(const char* message)
        : std::runtime_error(message) {}
};

class TapeError : public LtoArchiveError {
public:
    using LtoArchiveError::LtoArchiveError;
};

class IllegalWriteError : public TapeError {
public:
    using TapeError::TapeError;
};

class FormatError : public LtoArchiveError {
public:
    using LtoArchiveError::LtoArchiveError;
};

class CorruptIndexError : public FormatError {
public:
    using FormatError::FormatError;
};

class NotFoundError : public LtoArchiveError {
public:
    using LtoArchiveError::LtoArchiveError;
};

class GenerationError : public LtoArchiveError {
public:
    using LtoArchiveError::LtoArchiveError;
};

} // namespace lto_archive

#endif
