#pragma once
#include <mapped_file_io.hpp>

namespace mapped_file_io::testing {
int atomic_checkpoint(std::size_t, bool) noexcept;
bool atomics_available() noexcept;
std::error_code atomic_cause(std::string_view, MappedFileBytes, std::int64_t, WriteFailure &) noexcept;
std::error_code atomic_cause(int, MappedFileBytes, std::int64_t, WriteFailure &) noexcept;
bool has_cached_view(int fd);
} // namespace mapped_file_io::testing
