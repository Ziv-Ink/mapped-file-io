#pragma once

#include <mapped_file_io.hpp>
#include "../pattern.hpp"
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <mutex>
#include <thread>
#include <sys/stat.h>
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

namespace fixture {

namespace fs = std::filesystem;

inline void require(bool success, std::string_view message) {
    if (success)
        return;
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
}

class TempDirectory {
  public:
    explicit TempDirectory(const fs::path &parent) {
        auto pattern = (fs::absolute(parent) / "mapped-files.XXXXXX").string();
        if (const auto *directory = ::mkdtemp(pattern.data()))
            path = directory;
        else
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
    }

    TempDirectory(const TempDirectory &) = delete;
    TempDirectory &operator=(const TempDirectory &) = delete;

    ~TempDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    fs::path path;
};

inline bool matches_bytes(std::span<const std::byte> actual, std::span<const std::byte> expected) {
    return std::ranges::equal(actual, expected);
}

inline Buffer read_bytes(std::istream &input) {
    const std::string contents(std::istreambuf_iterator<char>(input), {});
    const auto bytes = std::as_bytes(std::span(contents));
    return {bytes.begin(), bytes.end()};
}

inline void write_file(const fs::path &path, const Buffer &bytes) {
    std::ofstream file(path, std::ios::binary);
    require(std::in_range<std::streamsize>(bytes.size()), "fixture size fits stream");
    file.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
    require(file.good(), "write fixture");
}

inline void flush_fixture(const fs::path &path) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    require(fd >= 0 && ::fsync(fd) == 0 && ::close(fd) == 0, "durable starting image");
}

} // namespace fixture
