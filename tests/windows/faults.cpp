#define NOMINMAX
#define _WIN32_WINNT 0x0602
#include <windows.h>
#include <atomic>
#include <cerrno>
static bool pretend_fat = false;
BOOL WINAPI mapped_io_test_volume(HANDLE h, LPWSTR n, DWORD a, LPDWORD b, LPDWORD c, LPDWORD d, LPWSTR fs,
                                  DWORD length) {
    const BOOL ok = GetVolumeInformationByHandleW(h, n, a, b, c, d, fs, length);
    if (ok && pretend_fat && length >= 6) {
        fs[0] = L'e';
        fs[1] = L'x';
        fs[2] = L'F';
        fs[3] = L'A';
        fs[4] = L'T';
        fs[5] = 0;
    }
    return ok;
}
static bool reject_write_map = false;
static bool reject_backup_rename = false;
LPVOID WINAPI mapped_io_test_map(HANDLE h, DWORD access, DWORD hi, DWORD lo, SIZE_T size) {
    if (reject_write_map && (access & FILE_MAP_WRITE)) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return MapViewOfFile(h, access, hi, lo, size);
}
BOOL WINAPI mapped_io_test_move(LPCWSTR a, LPCWSTR b, DWORD flags) {
    if (reject_backup_rename) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return MoveFileExW(a, b, flags);
}
#include <mapped_file_io.hpp>
#include "../atomic_support.hpp"
#include <filesystem>
using namespace mapped_file_io;
namespace fs = std::filesystem;
#include <fstream>
#include <iostream>
#include <cassert>
template <class F>
concept HasFd = requires(F file, ReadBatch &r, WriteBatch &w, MappedFileBytes b) {
    run(file, r);
    run(file, w);
    atomic_overwrite(file, b, 0);
};
template <class F>
concept HasFdBackup = requires(F fd, WriteBatch &w) { run("f", w, fd); };
static_assert(!HasFd<int> && !HasFdBackup<int> && HasFd<std::string_view>);
static_assert(!std::is_copy_constructible_v<ReadBatch> && std::is_nothrow_copy_constructible_v<WriteBatch>);
static void check(bool yes, int line) {
    if (!yes) {
        std::cerr << "fail " << line << "\n";
        std::exit(1);
    }
}
#define CHECK(x) (std::cerr << "check " << __LINE__ << std::endl, check((x), __LINE__))
static std::string get(const char *p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

namespace mapped_file_io::testing {
enum class AtomicFault { none, before_store, after_store };
static AtomicFault fault = AtomicFault::none;

int atomic_checkpoint(std::size_t, bool stored) noexcept {
    return fault == (stored ? AtomicFault::after_store : AtomicFault::before_store) ? EIO : 0;
}
} // namespace mapped_file_io::testing

int main() {
    std::ofstream("source", std::ios::binary) << "original";
    auto x = std::as_bytes(std::span("X", 1));
    WriteBatch w;
    w.overwrite(12, x);
    WriteFailure f;
    pretend_fat = true;
    CHECK(run("source", w, "unsupported", &f) == std::errc::operation_not_supported);
    CHECK(!fs::exists("unsupported") && get("source") == "original" && !f.original_may_have_changed);
    pretend_fat = false;
    reject_backup_rename = true;
    CHECK(run("source", w, "b1", &f) && f.backup == BackupState::not_published && !f.original_may_have_changed);
    CHECK(get("source") == "original" && !fs::exists("b1"));
    reject_backup_rename = false;
    reject_write_map = true;
    CHECK(run("source", w, "b2", &f) == FileError::partial_write);
    CHECK(f.backup == BackupState::durable && f.original_may_have_changed &&
          f.cause == std::error_code(ERROR_NOT_ENOUGH_MEMORY, std::system_category()));
    CHECK(f.starting_size == 8 && f.attempted_size == 13 && fs::file_size("source") == 13 &&
          get("b2") == "original");
    reject_write_map = false;
    for (auto &a : fs::directory_iterator("."))
        CHECK(!a.path().filename().string().starts_with(".mapped-file-io-backup-"));
    ReadBatch reads;
    std::atomic_int count{};
    auto replay = [](MappedFileBytes view, std::atomic_int &calls) noexcept -> std::error_code {
        if (calls++ == 0) {
            ULONG_PTR args[]{0, reinterpret_cast<ULONG_PTR>(view.data()), ERROR_READ_FAULT};
            RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
        }
        return {};
    };
    reads.add(replay, count);
    CHECK(!run("source", reads));
    CHECK(count == 2);
    reads.clear();
    std::array<std::atomic_int, 16> counts{};
    const DWORD submitter = GetCurrentThreadId();
    std::atomic<DWORD> fault_thread{};
    for (std::size_t i = 0; i < counts.size(); ++i) {
        reads.add([&, i](MappedFileBytes view) noexcept -> std::error_code {
            const auto previous = counts[i].fetch_add(1);
            // The scheduler gives the submitter the first contiguous range.
            if (i == counts.size() - 1 && previous == 0) {
                fault_thread.store(GetCurrentThreadId());
                ULONG_PTR args[]{0, reinterpret_cast<ULONG_PTR>(view.data()), ERROR_READ_FAULT};
                RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
            }
            return {};
        });
    }
    CHECK(!run("source", reads, ReadHint::compute_heavy));
    CHECK(fault_thread.load() != 0 && fault_thread.load() != submitter);
    for (auto &c : counts)
        CHECK(c == 2);
    reads.clear();
    reads.add([](MappedFileBytes) noexcept -> std::error_code { return atomic_overwrite("source", {}, 0); });
    CHECK(run("source", reads) == std::errc::operation_in_progress);
    reads.clear();
    reads.add([](MappedFileBytes view) noexcept -> std::error_code {
        ULONG_PTR args[]{0, reinterpret_cast<ULONG_PTR>(view.data()), ERROR_READ_FAULT};
        RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
        return {};
    });
    CHECK(run("source", reads) == FileError::mapping_recovery_timed_out);
    const auto before_atomic = get("source");
    const auto atomic_result = atomic_overwrite("source", x, 131073);
    if (fixture::expect_atomics) {
        CHECK(!atomic_result);
        CHECK(fs::file_size("source") == 131076);
        const auto text = get("source");
        CHECK(text[131073] == 'X' && text.back() == 0 && text[65536] == 0);
        CHECK(!atomic_overwrite("source", x, 131074));
        CHECK(get("source").substr(131072) == std::string("\0XX\0", 4));

        auto expected = get("source");
        CHECK(expected[2] != 'X');
        testing::fault = testing::AtomicFault::before_store;
        CHECK(atomic_overwrite("source", x, 2) == std::error_code(EIO, std::generic_category()));
        CHECK(get("source") == expected);
        testing::fault = testing::AtomicFault::after_store;
        CHECK(atomic_overwrite("source", x, 2) == FileError::partial_write);
        expected[2] = 'X';
        CHECK(get("source") == expected);
        testing::fault = testing::AtomicFault::none;
    } else {
        CHECK(atomic_result == std::errc::operation_not_supported);
        CHECK(get("source") == before_atomic);
    }
    // An independent opener can resize immediately after the final read callback.
    reads.clear();
    reads.add([](MappedFileBytes) noexcept -> std::error_code { return {}; });
    CHECK(!run("source", reads));
    HANDLE other = CreateFileW(L"source", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(other != INVALID_HANDLE_VALUE);
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = 1;
    CHECK(SetFileInformationByHandle(other, FileEndOfFileInfo, &eof, sizeof(eof)));
    CHECK(CloseHandle(other));
    std::cout << "passed failure, replay, atomic, lifetime and overload checks\n";
}
