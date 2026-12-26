#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace core {

// Adds a zlib stream's data to the end of out, false when the stream is damaged. For games that keep files packed
bool Inflate(const uint8_t* data, size_t size, std::vector<uint8_t>& out);

}  // namespace core
