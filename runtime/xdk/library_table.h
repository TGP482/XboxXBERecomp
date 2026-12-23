#pragma once
// finds a table of the library's in the title's own image, the SDK holds its hash alone
#include <cstddef>
#include <cstdint>
#include <span>

namespace dsound {

// FNV-1a
inline uint64_t Hash(std::span<const uint8_t> data) {
    uint64_t h = 0xCBF29CE484222325;
    for (uint8_t b : data) h = (h ^ b) * 0x100000001B3;
    return h;
}

// by the hash of its first bytes and of all of them
inline const uint8_t* FindTable(std::span<const uint8_t> xbe, size_t bytes, uint64_t first, uint64_t all) {
    constexpr size_t kFirstBytes = 32;
    for (size_t at = 0; at + bytes <= xbe.size(); at += 4) {
        if (Hash(xbe.subspan(at, kFirstBytes)) == first && Hash(xbe.subspan(at, bytes)) == all) return &xbe[at];
    }
    return nullptr;
}

}  // namespace dsound
