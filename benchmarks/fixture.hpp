#pragma once

#ifdef MAPPED_FILE_IO_REFERENCE_SOURCE
#include MAPPED_FILE_IO_REFERENCE_SOURCE
#else
#include <mapped_file_io.hpp>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

namespace bench {
#ifndef MAPPED_FILE_IO_REFERENCE_SOURCE
using namespace mapped_file_io;
#endif
namespace fs = std::filesystem;
using Bytes = std::vector<std::byte>;

inline void check(bool ok, const char *description) {
    if (!ok) throw std::runtime_error(description);
}
inline void check(std::error_code error) {
    if (error) throw std::system_error(error);
}

inline Bytes pattern(std::size_t size) {
    Bytes result(size);
    for (std::size_t i = 0; i < size; ++i)
        result[i] = std::byte((i * 17 + i / 251 + 3) & 0xff);
    return result;
}
inline std::uint64_t checksum(MappedFileBytes bytes) {
    std::uint64_t value = 14695981039346656037ULL;
    for (auto b : bytes) value = (value ^ std::to_integer<unsigned>(b)) * 1099511628211ULL;
    return value;
}
inline void write(const fs::path &file, MappedFileBytes data) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
    out.close();
    check(out.good(), "fixture write");
}
inline Bytes read(const fs::path &file) {
    Bytes result(static_cast<std::size_t>(fs::file_size(file)));
    std::ifstream input(file, std::ios::binary);
    input.read(reinterpret_cast<char *>(result.data()), static_cast<std::streamsize>(result.size()));
    check(input.good(), "fixture read");
    return result;
}
inline std::string utf8(const fs::path &path) {
    auto bytes = path.u8string();
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

// A dedicated child retains file identity across paired processes. Refuse to
// adopt an unrelated pre-existing directory bearing the same name.
inline fs::path fixture_directory(const fs::path &root, const char *child) {
    fs::create_directories(root);
    const auto dir = fs::absolute(root) / child;
    const auto marker = dir / "fixture.version";
    if (fs::create_directory(dir)) {
        std::ofstream output(marker);
        output << "mapped-file-io-bench-v1\n";
        output.close();
        check(output.good(), "fixture marker write");
    } else {
        std::ifstream input(marker);
        std::string version;
        std::getline(input, version);
        check(version == "mapped-file-io-bench-v1", "existing directory is not a benchmark fixture");
    }
#ifndef _WIN32
    // Some shared filesystems emulate mode bits. Let the backup probe report
    // what publication actually supports on the chosen filesystem.
    std::error_code permissions_error;
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, permissions_error);
    if (permissions_error)
        std::cerr << "fixture permissions: " << permissions_error.message() << '\n';
#endif
    return dir;
}
} // namespace bench
