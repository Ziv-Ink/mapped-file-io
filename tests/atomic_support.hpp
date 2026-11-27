#pragma once

#include <atomic>
#include <cstdint>

namespace fixture {
// Expected capability from the public platform contract. CMake supplies the
// build option separately because it is private to the linked archive.
#if !defined(MAPPED_FILE_IO_TEST_EXPECT_DISABLED_ATOMICS) && \
    (((defined(__linux__) || defined(__APPLE__)) && (defined(__aarch64__) || defined(__x86_64__))) || \
     (defined(_WIN32) && (defined(_M_ARM64) || defined(_M_X64))))
inline constexpr bool expect_atomics = std::atomic_ref<std::uint32_t>::is_always_lock_free &&
                                      std::atomic_ref<std::uint64_t>::is_always_lock_free &&
                                      std::atomic_ref<std::uint32_t>::required_alignment <= 4 &&
                                      std::atomic_ref<std::uint64_t>::required_alignment <= 8;
#else
inline constexpr bool expect_atomics = false;
#endif
} // namespace fixture
