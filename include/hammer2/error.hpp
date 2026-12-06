#pragma once

#include <stdexcept>
#include <string>

namespace hammer2 {

class Hammer2Error : public std::runtime_error {
public:
    explicit Hammer2Error(const std::string& message) : std::runtime_error(message) {}
};

class ChecksumError : public Hammer2Error {
public:
    explicit ChecksumError(const std::string& message) : Hammer2Error(message) {}
};

class NoSpaceError : public Hammer2Error {
public:
    explicit NoSpaceError(const std::string& message) : Hammer2Error(message) {}
};

class CorruptSuperBlockError : public Hammer2Error {
public:
    explicit CorruptSuperBlockError(const std::string& message) : Hammer2Error(message) {}
};

} // namespace hammer2
