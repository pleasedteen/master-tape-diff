// src/crc32.h -- shared CRC-32 (IEEE 802.3) helpers for reader and writer.
//
// Silence blocks restore millions to billions of zero samples, so the CRC of
// a long run of zero bytes must not be computed byte by byte.  CRC-32 update
// is linear over GF(2); the operator "append one zero byte" can therefore be
// exponentiated by squaring and applied to a 32-bit state in O(log n) matrix
// applications.  This keeps verification of a multi-gigabyte zero run
// constant-time and is exact (identical to the byte-at-a-time result).
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace archcmp {

inline const std::uint32_t* crc_table() {
    static const std::array<std::uint32_t, 256> tab = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    return tab.data();
}

inline std::uint32_t crc32_update(std::uint32_t crc, const std::uint8_t* p, std::size_t n) {
    const std::uint32_t* tab = crc_table();
    for (std::size_t i = 0; i < n; ++i) crc = tab[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

inline std::uint32_t crc32_bytes(const void* data, std::size_t n) {
    return crc32_update(0xFFFFFFFFu, static_cast<const std::uint8_t*>(data), n) ^ 0xFFFFFFFFu;
}

namespace detail {

// Linear operator on the raw 32-bit shift-register state: the image of every
// basis vector is one column, so applying it is an XOR of selected columns.
struct CrcOp {
    std::uint32_t col[32];
};

inline std::uint32_t crc_op_apply(const CrcOp& m, std::uint32_t x) {
    std::uint32_t y = 0;
    for (int i = 0; i < 32 && x; ++i, x >>= 1)
        if (x & 1u) y ^= m.col[i];
    return y;
}

// outer(inner(x))
inline CrcOp crc_op_compose(const CrcOp& outer, const CrcOp& inner) {
    CrcOp r{};
    for (int i = 0; i < 32; ++i) r.col[i] = crc_op_apply(outer, inner.col[i]);
    return r;
}

inline CrcOp crc_op_one_zero_byte() {
    CrcOp m{};
    const std::uint8_t zero = 0;
    for (int i = 0; i < 32; ++i) m.col[i] = crc32_update(std::uint32_t(1) << i, &zero, 1);
    return m;
}

// Powers of the "append one zero byte" operator: zero_powers()[k] advances by
// 2^k bytes.  64 entries cover any u64 byte count.
inline const CrcOp* zero_powers() {
    static const std::vector<CrcOp> powers = [] {
        std::vector<CrcOp> p(64);
        p[0] = crc_op_one_zero_byte();
        for (int k = 1; k < 64; ++k) p[k] = crc_op_compose(p[k - 1], p[k - 1]);
        return p;
    }();
    return powers.data();
}

}  // namespace detail

// Advances a raw CRC state (as used between crc32_update calls) over nbytes
// zero bytes.  Exact, O(log nbytes); handles multi-gigabyte runs.
inline std::uint32_t crc32_advance_zeros(std::uint32_t crc, std::uint64_t nbytes) {
    const detail::CrcOp* p = detail::zero_powers();
    for (int k = 0; nbytes; ++k, nbytes >>= 1)
        if (nbytes & 1u) crc = detail::crc_op_apply(p[k], crc);
    return crc;
}

}  // namespace archcmp
