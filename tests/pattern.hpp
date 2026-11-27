#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace fixture {
using Buffer = std::vector<std::byte>;

inline Buffer pattern(std::size_t size, std::uint64_t offset = 0, std::uint64_t seed = 0) {
    Buffer bytes(size);
    std::uint64_t word = 0;
    for (std::size_t i = 0; i < size; ++i, ++offset) {
        const auto byte = static_cast<unsigned>(offset % 8);
        if (i == 0 || byte == 0) {
            word = (offset / 8) ^ (seed * UINT64_C(0x9e3779b97f4a7c15));
            word += UINT64_C(0x9e3779b97f4a7c15);
            word = (word ^ (word >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
            word = (word ^ (word >> 27)) * UINT64_C(0x94d049bb133111eb);
            word ^= word >> 31;
        }
        bytes[i] = static_cast<std::byte>((word >> (8 * byte)) & 0xff);
    }
    return bytes;
}

} // namespace fixture
