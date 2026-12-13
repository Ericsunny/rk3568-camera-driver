#pragma once

#include <cstddef>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

namespace camera {
// Only adopt descriptors obtained with ownership, never a borrowed MPP fd.
// Destruction is for release. Data publication must still check sync/close.
class UniqueFd {
    int fd_ = -1;
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& from) noexcept : fd_(from.release()) {}
    UniqueFd& operator=(UniqueFd&& from) noexcept {
        if (this != &from) reset(from.release());
        return *this;
    }
    ~UniqueFd() { reset(); }
    int get() const noexcept { return fd_; }
    int release() noexcept { return std::exchange(fd_, -1); }
    void reset(int fd = -1) noexcept {
        if (fd_ != fd && fd_ >= 0) ::close(fd_);
        fd_ = fd;
    }
};

class Mapping {
    void* data_ = MAP_FAILED;
    size_t bytes_ = 0;
public:
    Mapping() = default;
    Mapping(void* address, size_t length) noexcept : data_(address), bytes_(length) {}
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    Mapping(Mapping&& from) noexcept { *this = std::move(from); }
    Mapping& operator=(Mapping&& from) noexcept {
        if (this != &from) {
            reset();
            data_ = std::exchange(from.data_, MAP_FAILED);
            bytes_ = std::exchange(from.bytes_, 0);
        }
        return *this;
    }
    ~Mapping() { reset(); }
    void* get() const noexcept { return data_; }
    void reset() noexcept {
        if (data_ != MAP_FAILED) ::munmap(data_, bytes_);
        data_ = MAP_FAILED;
        bytes_ = 0;
    }
};
} // namespace camera
