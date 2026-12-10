// src/reader.h -- internal buffered random-access reader shared by the reel
// decoder.  Uses a caller-supplied scratch buffer (a few KiB) instead of
// FILE* stdio buffering, so the resident set of an open reel stays bounded.
#pragma once

#include <cstddef>
#include <cstdint>
#include <array>
#include <cstring>
#include <cstdio>

namespace archcmp {
namespace detail {

// A tiny read-through window over one file.  Not thread-safe.
class Reader {
public:
    explicit Reader(std::FILE* f) : f_(f) {}

    bool seek(std::uint64_t off) {
        if (cached_ && off >= base_ && off < base_ + fill_) {
            pos_ = off;
            return true;
        }
        return refill(off);
    }

    // Reads n bytes at the current position into dst.  Stops at end of file.
    std::size_t read(void* dst, std::size_t n) {
        std::uint8_t* out = static_cast<std::uint8_t*>(dst);
        std::size_t got = 0;
        while (got < n) {
            std::size_t avail = cached_ ? fill_ - std::size_t(pos_ - base_) : 0;
            if (!avail) {
                if (!refill(pos_)) break;
                avail = fill_;
            }
            std::size_t take = n - got;
            if (take > avail) take = avail;
            std::memcpy(out + got, buf_.data() + std::size_t(pos_ - base_), take);
            pos_ += take;
            got += take;
        }
        return got;
    }

private:
    bool refill(std::uint64_t off) {
        base_ = off;
        fill_ = 0;
        cached_ = true;
        if (std::fseek(f_, long(off), SEEK_SET) != 0) return false;
        fill_ = std::fread(buf_.data(), 1, buf_.size(), f_);
        pos_ = off;
        return fill_ > 0;
    }

    std::FILE* f_;
    std::uint64_t base_ = 0;
    std::uint64_t pos_ = 0;
    std::size_t fill_ = 0;
    bool cached_ = false;
    std::array<std::uint8_t, 4096> buf_{};
};

}  // namespace detail
}  // namespace archcmp
