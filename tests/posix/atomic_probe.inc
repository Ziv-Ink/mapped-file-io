#include "probes.hpp"
namespace mapped_file_io::testing {
bool atomics_available() noexcept { return atomic_supported; }
std::error_code atomic_cause(std::string_view file, MappedFileBytes bytes, std::int64_t at,
                             WriteFailure &failure) noexcept {
    return detail::as_error_code([&] { return atomic_request(file, bytes, at, failure); });
}
std::error_code atomic_cause(int file, MappedFileBytes bytes, std::int64_t at, WriteFailure &failure) noexcept {
    return detail::as_error_code([&] { return atomic_request(file, bytes, at, failure); });
}
} // namespace mapped_file_io::testing
