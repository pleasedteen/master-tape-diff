// src/crc32.h -- shared CRC-32 (IEEE 802.3) helpers for reader and writer.
#pragma once
#include <cstddef>
#include <cstdint>

namespace archcmp {

inline const std::uint32_t* crc_table() {
    static std::uint32_t tab[256];
    static bool ready = false;
    if (!ready) {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tab[i] = c;
        }
        ready = true;
    }
    return tab;
}

inline std::uint32_t crc32_update(std::uint32_t crc, const std::uint8_t* p, std::size_t n) {
    const std::uint32_t* tab = crc_table();
    for (std::size_t i = 0; i < n; ++i) crc = tab[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

inline std::uint32_t crc32_bytes(const void* data, std::size_t n) {
    return crc32_update(0xFFFFFFFFu, static_cast<const std::uint8_t*>(data), n) ^ 0xFFFFFFFFu;
}

}  // namespace archcmp
