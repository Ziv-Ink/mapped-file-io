#if !defined(_MSC_VER) || defined(__clang__) || defined(__MINGW32__)
#error "The Windows mapped backend requires native MSVC with /EHsc"
#endif
#ifndef _CPPUNWIND
#error "The Windows mapped backend requires C++ exception handling (/EHsc)"
#endif
#ifndef _WIN64
#error "This backend requires 64-bit Windows"
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602 // FileIdInfo and effective token pseudo-handles.
#endif
#include <windows.h>
#include <winternl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <functional>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <queue>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

static_assert(sizeof(void *) == 8, "64-bit Windows required");

#include "mapped_file_io.hpp"
#ifdef MAPPED_FILE_IO_TEST_INTERCEPT
#include MAPPED_FILE_IO_TEST_INTERCEPT
#endif

namespace mapped_file_io {

using detail::as_error_code;
using detail::ReadJob;

namespace testing {
#ifdef MAPPED_FILE_IO_TEST_WORKER_LAUNCH
void before_worker_launch(std::size_t index);
#endif
#ifdef MAPPED_FILE_IO_TEST_ATOMIC_HOOKS
int atomic_checkpoint(std::size_t index, bool stored) noexcept;
#endif
} // namespace testing

//region Tuning

namespace {

namespace tuning {
inline constexpr std::size_t pool_capacity = 16;
static_assert(pool_capacity > 0);

inline constexpr std::size_t max_read_workers = 4;
// Small copy batches favor serial execution. Expensive independent callbacks can opt in earlier.
inline constexpr std::size_t min_parallel_read_jobs = 16;
inline constexpr std::size_t min_parallel_compute_jobs = 2;
static_assert(max_read_workers > 0 && min_parallel_compute_jobs >= 2 && min_parallel_read_jobs >= min_parallel_compute_jobs);

struct MappedReadTuning {
    static constexpr auto poll_interval = std::chrono::milliseconds(50);
    static constexpr auto stability_window = std::chrono::milliseconds(200);
    static constexpr auto recovery_budget = std::chrono::seconds(1);
};

// Preserve the existing staged-write cutoffs; mixed and overwrite work have separate thresholds.
inline constexpr std::size_t staged_workers = 4;
inline constexpr std::size_t parallel_mixed_bytes = 4 * 1024 * 1024;
inline constexpr std::size_t parallel_overwrite_bytes = 4 * 1024 * 1024;
inline constexpr std::size_t minimum_bytes_per_piece = 4096;
static_assert(staged_workers > 0);

struct WriteTuning {
    static constexpr std::size_t maximum_requests = 1'000'000;
    static constexpr std::size_t backup_copy_chunk_bytes = 256 * 1024;
    static constexpr std::size_t minimum_parallel_plan_requests = 8192;
    static constexpr int max_write_workers = 4; // Edit validation only.
};
inline constexpr std::size_t max_workers = std::max({
    max_read_workers, staged_workers, static_cast<std::size_t>(WriteTuning::max_write_workers)});
} // namespace tuning

using tuning::MappedReadTuning;
using tuning::WriteTuning;

} // namespace

//endregion Tuning
//region Worker execution

namespace {

struct WorkerRange {
    std::size_t begin;
    std::size_t size;
};

// Distribute the remainder one item at a time to the first workers.
constexpr WorkerRange worker_range(std::size_t total, std::size_t workers, std::size_t index) noexcept {
    const auto base = total / workers;
    const auto extra = total % workers;
    return {base * index + std::min(index, extra), base + (index < extra ? 1U : 0U)};
}
thread_local bool in_worker_team = false;


// Each library image owns its helpers. A submission borrows only idle slots;
// a simultaneous caller can always run on its own thread without waiting for one.
class WorkerPool {
    enum class State : unsigned { idle, reserved, running, finished, stopping };
    struct Batch {
        void *context;
        void (*execute)(void *, std::size_t, std::size_t) noexcept;
        std::size_t count = 1;
    };
    struct Slot {
        std::atomic<State> state{State::idle};
        std::thread thread;
        Batch *batch{};
        std::size_t index{};
    };
    std::array<Slot, tuning::max_workers - 1> slots_{};

    static void serve(Slot &slot) noexcept {
        in_worker_team = true;
        for (;;) {
            const auto state = slot.state.load(std::memory_order_acquire);
            if (state == State::stopping)
                return;
            if (state != State::running) {
                slot.state.wait(state, std::memory_order_acquire);
                continue;
            }
            auto &batch = *slot.batch;
            batch.execute(batch.context, slot.index, batch.count);
            slot.state.store(State::finished, std::memory_order_release);
            slot.state.notify_all();
        }
    }

public:
    // Destruction follows the last API call, as required for unloading an image.
    ~WorkerPool() {
        for (auto &slot : slots_) {
            if (slot.thread.joinable()) {
                slot.state.store(State::stopping, std::memory_order_release);
                slot.state.notify_all();
                slot.thread.join();
            }
        }
    }

    template<class Work>
    void run(std::size_t requested, Work &work) noexcept {
        Batch batch{&work, [](void *ctx, std::size_t index, std::size_t count) noexcept {
            (*static_cast<Work *>(ctx))(index, count);
        }};
        std::array<Slot *, tuning::max_workers - 1> borrowed{};
        bool can_grow = true;
        for (auto &slot : slots_) {
            if (batch.count >= requested)
                break;
            auto expected = State::idle;
            if (!slot.state.compare_exchange_strong(expected, State::reserved, std::memory_order_acquire))
                continue;
            if (!slot.thread.joinable() && can_grow) {
                try {
#ifdef MAPPED_FILE_IO_TEST_WORKER_LAUNCH
                    testing::before_worker_launch(batch.count);
#endif
                    slot.thread = std::thread(serve, std::ref(slot));
                } catch (const std::system_error &) {
                    can_grow = false;
                } catch (const std::bad_alloc &) {
                    can_grow = false;
                }
            }
            if (!slot.thread.joinable()) {
                slot.state.store(State::idle, std::memory_order_release);
                continue;
            }
            borrowed[batch.count - 1] = &slot;
            slot.index = batch.count++;
            slot.batch = &batch;
        }

        const auto helpers = std::span(borrowed).first(batch.count - 1);
        for (auto *slot : helpers) {
            slot->state.store(State::running, std::memory_order_release);
            slot->state.notify_all();
        }
        in_worker_team = true;
        work(0, batch.count);
        in_worker_team = false;
        for (auto *slot : helpers) {
            slot->state.wait(State::running, std::memory_order_acquire);
            slot->state.store(State::idle, std::memory_order_release);
        }
    }
};

WorkerPool &worker_pool() noexcept {
    static WorkerPool pool;
    return pool;
}

template<class Work>
void run_workers(std::size_t requested, Work work) noexcept {
    static_assert(std::is_nothrow_invocable_v<Work &, std::size_t, std::size_t>);
    if constexpr (tuning::max_workers > 1) {
        if (requested > 1 && !in_worker_team) {
            worker_pool().run(requested, work);
            return;
        }
    }
    work(0, 1);
}

// Static ranges preserve submission order within each worker.
template<class Work>
void for_each_job(std::size_t jobs, std::size_t workers, Work work) noexcept {
    run_workers(workers, [&](std::size_t index, std::size_t count) noexcept {
        const auto range = worker_range(jobs, count, index);
        for (auto i = range.begin; i < range.begin + range.size; ++i)
            work(i, index);
    });
}

} // namespace

//endregion Worker execution


namespace {
std::error_code win_error(DWORD code = GetLastError()) noexcept {
    if (code == ERROR_HANDLE_EOF)
        return FileError::unexpected_eof;
    return {static_cast<int>(code), std::system_category()};
}
namespace fs = std::filesystem;


struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE h = INVALID_HANDLE_VALUE) noexcept : value(h) {}
    Handle(Handle &&other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    Handle(const Handle &) = delete;
    ~Handle() {
        if (value && value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
    }
};

constexpr DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

bool valid_path_form(std::string_view path) noexcept { return !path.empty() && path.find('\0') == path.npos; }

fs::path path_from_utf8(std::string_view path) {
    const auto *first = reinterpret_cast<const char8_t *>(path.data());
    return fs::path(std::u8string_view(first, path.size()));
}

std::expected<FILE_ID_INFO, std::error_code> identity(HANDLE handle) {
    FILE_ID_INFO id{};
    if (!GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id)))
        return std::unexpected(win_error());
    return id;
}

bool same_file(const FILE_ID_INFO &a, const FILE_ID_INFO &b) noexcept {
    return a.VolumeSerialNumber == b.VolumeSerialNumber &&
           std::memcmp(a.FileId.Identifier, b.FileId.Identifier, sizeof(a.FileId.Identifier)) == 0;
}

std::expected<Handle, std::error_code> open_metadata(const fs::path &path) {
    Handle h(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, sharing, nullptr, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (h.value == INVALID_HANDLE_VALUE)
        return std::unexpected(win_error());
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h.value, &info))
        return std::unexpected(win_error());
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || GetFileType(h.value) != FILE_TYPE_DISK)
        return std::unexpected(make_error_code(FileError::not_regular_file));
    return h;
}

std::error_code check_path(const fs::path &path, const FILE_ID_INFO &wanted,
                           std::int64_t *observed_size = nullptr) {
#if defined(NTDDI_WIN11_ZN) && NTDDI_VERSION >= NTDDI_WIN11_ZN
    // Windows 11 can fetch a regular file's identity without opening a second handle.
    static const auto stat_by_name = std::bit_cast<decltype(&GetFileInformationByName)>(
        GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "GetFileInformationByName"));
    FILE_STAT_BASIC_INFORMATION stat{};
    if (stat_by_name && stat_by_name(path.c_str(), FileStatBasicByNameInfo, &stat, sizeof(stat)) &&
        !(stat.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
        stat.VolumeSerialNumber.QuadPart != 0) {
        const FILE_ID_INFO found{static_cast<ULONGLONG>(stat.VolumeSerialNumber.QuadPart), stat.FileId128};
        if (!same_file(found, wanted))
            return FileError::file_changed;
        if (observed_size)
            *observed_size = stat.EndOfFile.QuadPart;
        return {};
    }
#endif
    auto h = open_metadata(path);
    if (!h)
        return h.error();
    auto observed = identity(h->value);
    if (!observed)
        return observed.error();
    if (!same_file(*observed, wanted))
        return FileError::file_changed;
    if (observed_size) {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(h->value, &size))
            return win_error();
        *observed_size = size.QuadPart;
    }
    return {};
}

// Once a write or backup is in progress, losing its name invalidates that publication.
std::error_code verify_write_path(const fs::path &path, const FILE_ID_INFO &wanted) {
    const auto error = check_path(path, wanted);
    if (error == std::errc::no_such_file_or_directory || error == FileError::not_regular_file)
        return FileError::file_changed;
    return error;
}

std::expected<std::int64_t, std::error_code> length(HANDLE h) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size))
        return std::unexpected(win_error());
    return size.QuadPart;
}
struct Operation {
    OVERLAPPED io{};
    explicit Operation(std::int64_t offset = 0, HANDLE event = nullptr) noexcept {
        io.Offset = static_cast<DWORD>(offset);
        io.OffsetHigh = static_cast<DWORD>(static_cast<std::uint64_t>(offset) >> 32);
        io.hEvent = event;
    }
    std::error_code finish(HANDLE file, BOOL started, DWORD &done) noexcept {
        if (!started && GetLastError() != ERROR_IO_PENDING)
            return win_error();
        return GetOverlappedResult(file, &io, &done, TRUE) ? std::error_code{} : win_error();
    }
};

struct TransferResult {
    std::error_code error{};
    std::size_t done{};
};

template<bool write>
TransferResult transfer(HANDLE file, std::byte *data, std::size_t count, std::int64_t offset) noexcept {
    TransferResult result;
    while (result.done < count) {
        Operation op(offset + static_cast<std::int64_t>(result.done));
        const auto n = static_cast<DWORD>(std::min<std::size_t>(count - result.done, MAXDWORD));
        DWORD done{};
        BOOL started;
        if constexpr (write) started = WriteFile(file, data + result.done, n, nullptr, &op.io);
        else started = ReadFile(file, data + result.done, n, nullptr, &op.io);
        result.error = op.finish(file, started, done);
        if (result.error) break;
        if (!done) {
            result.error = write ? std::make_error_code(std::errc::io_error)
                                 : make_error_code(FileError::unexpected_eof);
            break;
        }
        result.done += done;
    }
    return result;
}

std::expected<Handle, std::error_code> locked_handle(HANDLE anchor, DWORD access, bool write) {
    Handle h(ReOpenFile(anchor, access, sharing, FILE_FLAG_OVERLAPPED));
    if (h.value == INVALID_HANDLE_VALUE)
        return std::unexpected(win_error());
    Operation op;
    DWORD ignored{};
    if (auto ec = op.finish(
            h.value, LockFileEx(h.value, write ? LOCKFILE_EXCLUSIVE_LOCK : 0, 0, MAXDWORD, MAXDWORD, &op.io),
            ignored))
        return std::unexpected(ec);
    return h;
}

// Handle only storage faults inside the current worker's borrowed view.
int in_page_filter(const EXCEPTION_POINTERS *info, MappedFileBytes view) noexcept {
    const auto &record = *info->ExceptionRecord;
    if (record.ExceptionCode != EXCEPTION_IN_PAGE_ERROR || record.NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    const auto base = reinterpret_cast<ULONG_PTR>(view.data());
    const auto at = record.ExceptionInformation[1];
    return at >= base && at - base < view.size() ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

thread_local bool inside_mapping = false;
bool mapped_guard_active_on_thread() noexcept { return inside_mapping; }

// Keep SEH in a leaf frame. C++ owners and worker synchronization live outside it.
bool invoke_view(MappedFileBytes bytes, void (*invoke)(void *) noexcept, void *context) noexcept {
    __try {
        invoke(context);
        return true;
    } __except (in_page_filter(GetExceptionInformation(), bytes)) {
        return false;
    }
}

template<class Work>
bool guarded_mapped_access(MappedFileBytes bytes, Work &work) noexcept {
    inside_mapping = true;
    const bool ok = invoke_view(bytes, [](void *p) noexcept { (*static_cast<Work *>(p))(); }, &work);
    inside_mapping = false;
    return ok;
}

class Mapping {
    const std::size_t size_;
    const std::uint64_t offset_;
    std::byte *address_ = nullptr;
public:
    explicit Mapping(std::size_t size, std::uint64_t offset = 0) noexcept : size_(size), offset_(offset) {}
    Mapping(const Mapping &) = delete;
    Mapping &operator=(const Mapping &) = delete;
    ~Mapping() { (void)unmap(); }

    std::error_code open(HANDLE file, bool writable) noexcept {
        if (!size_) return {};
        Handle section(CreateFileMappingW(file, nullptr, writable ? PAGE_READWRITE : PAGE_READONLY,
                                          0, 0, nullptr));
        if (!section.value) return win_error();
        address_ = static_cast<std::byte *>(MapViewOfFile(section.value, writable ? FILE_MAP_WRITE : FILE_MAP_READ,
            static_cast<DWORD>(offset_ >> 32), static_cast<DWORD>(offset_), size_));
        return address_ ? std::error_code{} : win_error();
    }
    std::span<std::byte> bytes() const noexcept { return {address_, address_ ? size_ : 0}; }

    std::error_code unmap() noexcept {
        if (address_ && !UnmapViewOfFile(address_)) return win_error();
        address_ = nullptr;
        return {};
    }
};

struct PooledFile {
    Handle anchor;
    FILE_ID_INFO id;
    std::mutex writer_mutex;
    std::mutex cache_mutex;
    // A strong idle view can prevent a different process from shortening the file.
    std::weak_ptr<Mapping> cached;
    std::vector<std::byte> backup_buffer;
    PooledFile(Handle h, FILE_ID_INFO identity) : anchor(std::move(h)), id(identity) {}
};

std::expected<std::shared_ptr<PooledFile>, std::error_code> acquire(const fs::path &path) {
    auto anchor = open_metadata(path);
    if (!anchor) return std::unexpected(anchor.error());
    auto id = identity(anchor->value);
    if (!id) return std::unexpected(id.error());
    static std::mutex mutex;
    static std::list<std::shared_ptr<PooledFile>> files;
    std::lock_guard lock(mutex);
    auto it = std::ranges::find_if(files, [&](const auto &f) { return same_file(f->id, *id); });
    if (it != files.end()) {
        files.splice(files.end(), files, it);
        return files.back();
    }
    if (files.size() >= tuning::pool_capacity) {
        auto idle = std::ranges::find_if(files, [](const auto &f) { return f.use_count() == 1; });
        if (idle == files.end()) return std::unexpected(std::make_error_code(std::errc::no_buffer_space));
        files.erase(idle);
    }
    return files.emplace_back(std::make_shared<PooledFile>(std::move(*anchor), *id));
}

struct ReadAttempt {
    bool fault = false;
    std::error_code error;
};

using ReadJobs = std::span<const std::unique_ptr<ReadJob>>;

ReadAttempt run_read_attempt(MappedFileBytes bytes, ReadJobs jobs, ReadHint hint) {
    constexpr auto max_workers = tuning::max_read_workers;
    ReadAttempt attempt;
    const auto cutoff = hint == ReadHint::compute_heavy ? tuning::min_parallel_compute_jobs : tuning::min_parallel_read_jobs;
    auto workers = jobs.size() >= cutoff ? std::min(max_workers, jobs.size()) : 1;
    std::array<ReadAttempt, max_workers> outcomes{};
    run_workers(workers, [&](std::size_t part, std::size_t count) noexcept {
        auto &outcome = outcomes[part];
        const auto range = worker_range(jobs.size(), count, part);
        auto work = [&]() noexcept {
            for (const auto &job : jobs.subspan(range.begin, range.size)) {
                outcome.error = job->invoke(bytes);
                if (outcome.error)
                    break;
            }
        };
        outcome.fault = !guarded_mapped_access(bytes, work);
    });
    for (const auto &outcome : outcomes) {
        attempt.fault |= outcome.fault;
        if (!attempt.error)
            attempt.error = outcome.error;
    }
    return attempt;
}


std::error_code read_jobs(std::string_view name, ReadJobs jobs, ReadHint hint) {
    const auto path = fs::absolute(path_from_utf8(name));
    auto file = acquire(path);
    if (!file) return file.error();
    auto h = locked_handle((*file)->anchor.value, GENERIC_READ, false);
    if (!h) return h.error();
    const auto error = as_error_code([&]() -> std::error_code {
        using Clock = std::chrono::steady_clock;
        std::optional<Clock::time_point> deadline;
        for (;;) {
            if (deadline && Clock::now() >= *deadline) return FileError::mapping_recovery_timed_out;
            std::int64_t size{};
            if (auto ec = check_path(path, (*file)->id, &size)) return ec;
            std::shared_ptr<Mapping> view;
            {
                std::lock_guard lock((*file)->cache_mutex);
                view = (*file)->cached.lock();
                if (!view || view->bytes().size() != static_cast<std::size_t>(size)) {
                    auto fresh = std::make_shared<Mapping>(size);
                    if (auto ec = fresh->open(h->value, false)) return ec;
                    view = std::move(fresh);
                    (*file)->cached = view;
                }
            }
            const auto result = run_read_attempt(view->bytes(), jobs, hint);
            std::int64_t after{};
            if (auto ec = check_path(path, (*file)->id, &after)) return ec;
            if (!result.fault && after >= size) return result.error;
            {
                std::lock_guard lock((*file)->cache_mutex);
                if ((*file)->cached.lock() == view) (*file)->cached.reset();
            }
            view.reset();
            if (!deadline) deadline = Clock::now() + MappedReadTuning::recovery_budget;
            auto stable_since = Clock::now();
            do {
                if (Clock::now() >= *deadline) return FileError::mapping_recovery_timed_out;
                std::this_thread::sleep_for(MappedReadTuning::poll_interval);
                auto current = length(h->value);
                if (!current) return current.error();
                if (*current != after) {
                    stable_since = Clock::now();
                    after = *current;
                }
            } while (Clock::now() - stable_since < MappedReadTuning::stability_window);
        }
    });
    OVERLAPPED op{};
    if (!UnlockFileEx(h->value, 0, MAXDWORD, MAXDWORD, &op) && !error)
        return win_error();
    return error;
}
struct WriteOperation {
    std::int64_t offset;
    std::span<const std::byte> source;
    std::size_t request_index;

    [[nodiscard]] std::int64_t end() const noexcept {
        return offset + static_cast<std::int64_t>(source.size());
    }

    // Callers clip the file range to this operation before taking a slice.
    [[nodiscard]] std::span<const std::byte> source_slice(std::int64_t begin, std::int64_t stop) const noexcept {
        return source.subspan(static_cast<std::size_t>(begin - offset),
                              static_cast<std::size_t>(stop - begin));
    }
};

struct MoveOperation {
    std::int64_t source;
    std::int64_t destination;
    std::int64_t size;
};

struct WritePlan {
    std::array<WriteOperation, 1> single{};
    std::vector<WriteOperation> writes;
    std::vector<MoveOperation> moves;
    std::vector<WriteRange> zeroes;
    std::int64_t size = 0;
    bool inline_write = false;
    bool mixed = false;

    [[nodiscard]] std::span<const WriteOperation> operations() const noexcept {
        if (inline_write)
            return single;
        return writes;
    }
};

[[nodiscard]] bool valid_backup_path_form(std::string_view path) noexcept {
    if (!valid_path_form(path))
        return false;
    const auto separator = path.find_last_of("/\\");
    const auto name = separator == std::string_view::npos ? path : path.substr(separator + 1);
    return !name.empty() && name != "." && name != "..";
}

[[nodiscard]] std::size_t edit_size(const WriteRequest &request) noexcept {
    return request.kind == EditKind::erase ? request.erase_count : request.source.size();
}

// Original-coordinate edit validation and layout for staged mapped publication.
[[nodiscard]] std::errc write_shape_error(const WriteRequest &request) noexcept {
    if (request.file_offset < 0)
        return std::errc::invalid_argument;
    switch (request.kind) {
    case EditKind::erase:
        if (!request.source.empty())
            return std::errc::invalid_argument;
        break;
    case EditKind::overwrite:
    case EditKind::insert:
        if (request.erase_count != 0)
            return std::errc::invalid_argument;
        break;
    default:
        return std::errc::invalid_argument;
    }
    const auto size = edit_size(request);
    const auto room = std::numeric_limits<std::int64_t>::max() - request.file_offset;
    if (!std::in_range<std::int64_t>(size) ||
        (request.kind != EditKind::insert && size > static_cast<std::uint64_t>(room)))
        return std::errc::value_too_large;
    return {};
}

[[nodiscard]] std::error_code validate_write_requests(std::span<const WriteRequest> requests,
                                                     std::size_t &effective,
                                                     WriteFailure &failure) {
    std::vector<std::errc> errors;
    if (requests.size() >= WriteTuning::minimum_parallel_plan_requests &&
        requests.size() <= WriteTuning::maximum_requests && !in_worker_team) {
        errors.resize(requests.size());
        for_each_job(requests.size(), WriteTuning::max_write_workers, [&](std::size_t i, std::size_t) noexcept {
            errors[i] = write_shape_error(requests[i]);
        });
    }
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto &request = requests[i];
        auto error = errors.empty() ? write_shape_error(request) : errors[i];
        if (error == std::errc{} && edit_size(request) != 0 && ++effective > WriteTuning::maximum_requests)
            error = std::errc::value_too_large;
        if (error != std::errc{}) {
            failure.request_index = i;
            failure.original_request_offset = request.file_offset;
            return std::make_error_code(error);
        }
    }
    return {};
}

void resolve_overlaps(std::vector<WriteOperation> &writes) {
    const auto out_of_order = [](const auto &left, const auto &right) { return left.end() > right.offset; };
    if (std::ranges::adjacent_find(writes, out_of_order) == writes.end())
        return;
    std::ranges::sort(writes, {}, &WriteOperation::offset);
    if (std::ranges::adjacent_find(writes, out_of_order) == writes.end())
        return;

    const auto submitted_earlier = [](const WriteOperation *left, const WriteOperation *right) {
        return left->request_index < right->request_index;
    };
    std::priority_queue<const WriteOperation *, std::vector<const WriteOperation *>, decltype(submitted_earlier)>
        active(submitted_earlier);
    std::vector<WriteOperation> resolved;
    resolved.reserve(writes.size());
    auto next = writes.begin();
    auto cursor = next->offset;
    while (next != writes.end() || !active.empty()) {
        while (!active.empty() && active.top()->end() <= cursor)
            active.pop();
        if (active.empty()) {
            if (next == writes.end())
                break;
            cursor = next->offset;
        }
        while (next != writes.end() && next->offset == cursor)
            active.push(&*next++);
        const auto &winner = *active.top();
        const auto end = next == writes.end() ? winner.end() : std::min(winner.end(), next->offset);
        if (!resolved.empty() && resolved.back().request_index == winner.request_index &&
            resolved.back().end() == cursor) {
            const auto begin = resolved.back().offset;
            resolved.back().source = winner.source_slice(begin, end);
        } else {
            resolved.push_back({cursor, winner.source_slice(cursor, end),
                                winner.request_index});
        }
        cursor = end;
    }
    writes = std::move(resolved);
}

void plan_writes(std::span<const WriteRequest> requests, std::size_t effective,
                 std::int64_t original_size, WritePlan &plan) {
    plan.size = original_size;
    plan.inline_write = effective == 1;
    if (!plan.inline_write)
        plan.writes.reserve(effective);
    bool ordered_disjoint = true;
    std::int64_t last_end = 0;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto &request = requests[i];
        if (request.source.empty())
            continue;
        const WriteOperation operation{request.file_offset, request.source, i};
        ordered_disjoint &= operation.offset >= last_end;
        last_end = operation.end();
        plan.size = std::max(plan.size, last_end);
        if (plan.inline_write)
            plan.single.front() = operation;
        else
            plan.writes.push_back(operation);
    }
    if (!ordered_disjoint)
        resolve_overlaps(plan.writes);
}

void add_erasure(std::map<std::int64_t, std::int64_t> &erasures, std::int64_t &erased,
                 std::int64_t begin, std::int64_t end) {
    auto next = erasures.lower_bound(begin);
    if (next != erasures.begin() && std::prev(next)->second >= begin)
        --next;
    while (next != erasures.end() && next->first <= end) {
        begin = std::min(begin, next->first);
        end = std::max(end, next->second);
        erased -= next->second - next->first;
        next = erasures.erase(next);
    }
    erasures.emplace_hint(next, begin, end);
    erased += end - begin;
}

[[nodiscard]] std::error_code plan_mixed_layout(std::span<const WriteRequest> requests,
                                                std::int64_t original_size,
                                                WritePlan &plan, WriteFailure &failure) {
    std::vector<WriteOperation> overlays;
    std::vector<std::pair<std::int64_t, std::size_t>> inserts;
    std::map<std::int64_t, std::int64_t> erasures;
    std::int64_t extent = original_size;
    std::int64_t erased = 0;
    std::uint64_t inserted = 0;
    constexpr auto maximum_offset = std::numeric_limits<std::int64_t>::max();
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto &request = requests[i];
        const auto length = static_cast<std::int64_t>(edit_size(request));
        if (length == 0)
            continue;
        std::error_code error;
        const auto at = request.file_offset;
        switch (request.kind) {
        case EditKind::insert:
            if (at > original_size) {
                error = std::make_error_code(std::errc::invalid_argument);
                break;
            }
            inserts.emplace_back(at, i);
            inserted += static_cast<std::uint64_t>(length);
            if (inserted > static_cast<std::uint64_t>(maximum_offset - (extent - erased))) {
                error = std::make_error_code(std::errc::value_too_large);
                break;
            }
            break;
        case EditKind::erase: {
            if (at + length > original_size) {
                error = std::make_error_code(std::errc::invalid_argument);
                break;
            }
            add_erasure(erasures, erased, at, at + length);
            break;
        }
        case EditKind::overwrite: {
            const auto end = at + length;
            overlays.push_back({at, request.source, i});
            extent = std::max(extent, end);
            break;
        }
        }
        if (!error && inserted > static_cast<std::uint64_t>(maximum_offset - (extent - erased)))
            error = std::make_error_code(std::errc::value_too_large);
        if (error) {
            failure.request_index = i;
            failure.original_request_offset = at;
            return error;
        }
    }

    resolve_overlaps(overlays);
    std::ranges::sort(inserts);
    auto insert = inserts.begin();
    auto erase = erasures.begin();
    auto overlay = overlays.begin();
    std::int64_t cursor = 0;
    std::int64_t output = 0;
    for (;;) {
        while (insert != inserts.end() && insert->first == cursor) {
            const auto index = insert++->second;
            const auto &request = requests[index];
            plan.writes.push_back({output, request.source, index});
            output += static_cast<std::int64_t>(request.source.size());
        }
        if (cursor == extent)
            break;
        while (erase != erasures.end() && erase->second <= cursor)
            ++erase;
        while (overlay != overlays.end() && overlay->end() <= cursor)
            ++overlay;
        auto end = insert == inserts.end() ? extent : insert->first;
        if (erase != erasures.end() && erase->first <= cursor) {
            cursor = std::min(end, erase->second);
            continue;
        }
        if (erase != erasures.end())
            end = std::min(end, erase->first);
        if (overlay != overlays.end() && overlay->offset <= cursor) {
            end = std::min(end, overlay->end());
            plan.writes.push_back({output, overlay->source_slice(cursor, end),
                                   overlay->request_index});
        } else {
            if (overlay != overlays.end())
                end = std::min(end, overlay->offset);
            if (cursor < original_size) {
                end = std::min(end, original_size);
                if (output != cursor)
                    plan.moves.push_back({cursor, output, end - cursor});
            } else if (output < original_size) {
                // Existing bytes in the translated hole must be zeroed explicitly.
                plan.zeroes.push_back({output, std::min(output + (end - cursor), original_size)});
            }
        }
        output += end - cursor;
        cursor = end;
    }
    plan.size = output;
    plan.mixed = true;
    return {};
}
void record_affected(WriteFailure &failure, WriteRange range) noexcept {
    for (std::size_t i = 0; i < failure.affected_count;) {
        const auto previous = failure.affected[i];
        if (previous.end < range.begin || range.end < previous.begin) {
            ++i;
            continue;
        }
        range.begin = std::min(range.begin, previous.begin);
        range.end = std::max(range.end, previous.end);
        failure.affected[i] = failure.affected[--failure.affected_count];
    }
    if (failure.affected_count == failure.affected.size()) {
        for (const auto &previous : failure.affected) {
            range.begin = std::min(range.begin, previous.begin);
            range.end = std::max(range.end, previous.end);
        }
        failure.affected_count = 0;
        failure.approximate = true;
    }
    failure.affected[failure.affected_count++] = range;
    failure.original_may_have_changed = true;
}
struct StagedPiece {
    std::size_t output, scratch, size;
    const std::byte *payload;
    std::optional<std::size_t> original;
};

struct StagedLayout {
    std::array<StagedPiece, 1> single{};
    std::vector<StagedPiece> multiple;
    const bool inline_piece;
    std::size_t dirty = 0;

    explicit StagedLayout(std::size_t count) : inline_piece(count == 1) {
        if (count > 1) multiple.reserve(count);
    }

    // Construct the view from this object's storage, including after a move.
    [[nodiscard]] std::span<const StagedPiece> pieces() const noexcept {
        return inline_piece ? std::span<const StagedPiece>(single) : multiple;
    }

    void append(std::int64_t output, std::size_t length, const std::byte *payload,
                std::optional<std::size_t> original) {
        const StagedPiece piece{static_cast<std::size_t>(output), dirty, length, payload, original};
        if (inline_piece) single[0] = piece;
        else multiple.push_back(piece);
        dirty += length;
    }
};

StagedLayout staged_layout(const WritePlan &plan) {
    const auto operations = plan.operations();
    constexpr auto max_count = std::numeric_limits<std::size_t>::max();
    if (plan.moves.size() > max_count - operations.size() ||
        plan.zeroes.size() > max_count - operations.size() - plan.moves.size())
        throw std::length_error("Too many staged pieces");
    StagedLayout layout(operations.size() + plan.moves.size() + plan.zeroes.size());
    for (const auto &op : operations)
        layout.append(op.offset, op.source.size(), op.source.data(), {});
    for (const auto &move : plan.moves)
        layout.append(move.destination, static_cast<std::size_t>(move.size), nullptr,
                      static_cast<std::size_t>(move.source));
    for (const auto &range : plan.zeroes)
        layout.append(range.begin, static_cast<std::size_t>(range.end - range.begin), nullptr, {});
    return layout;
}

enum class CopyPhase { gather, publish };

template<CopyPhase phase>
std::error_code copy_staged_pieces(const StagedLayout &layout, std::byte *scratch,
                                   std::span<std::byte> mapped, std::size_t workers) noexcept {
    std::array<bool, tuning::staged_workers> faults{};
    const auto pieces = layout.pieces();
    run_workers(workers, [&](std::size_t part, std::size_t count) noexcept {
        auto copy = [&]() noexcept {
            const auto range = worker_range(layout.dirty, count, part);
            const auto first = range.begin;
            const auto end = first + range.size;
            auto it = std::lower_bound(pieces.begin(), pieces.end(), first,
                [](const StagedPiece &p, std::size_t offset) { return p.scratch + p.size <= offset; });
            for (; it != pieces.end() && it->scratch < end; ++it) {
                const auto begin = std::max(first, it->scratch);
                const auto skip = begin - it->scratch;
                const auto size = std::min(end, it->scratch + it->size) - begin;
                if constexpr (phase == CopyPhase::publish)
                    std::memcpy(mapped.data() + it->output + skip, scratch + begin, size);
                else if (it->payload)
                    std::memcpy(scratch + begin, it->payload + skip, size);
                else if (it->original)
                    std::memcpy(scratch + begin, mapped.data() + *it->original + skip, size);
                // A zero range uses the zero-initialized scratch bytes.
            }
        };
        faults[part] = !guarded_mapped_access(mapped, copy);
    });
    if (std::ranges::any_of(faults, std::identity{})) return FileError::file_changed;
    return {};
}
std::error_code flush(HANDLE h) noexcept { return FlushFileBuffers(h) ? std::error_code{} : win_error(); }

fs::path recovery_path(const fs::path &canonical) {
    auto name = canonical.stem();
    name += L".backup";
    name += canonical.extension();
    return canonical.parent_path() / name;
}

std::error_code check_recovery_file(const fs::path &reserved) {
    if (GetFileAttributesW(reserved.c_str()) != INVALID_FILE_ATTRIBUTES)
        return FileError::recovery_required;
    auto ec = win_error();
    return ec == std::errc::no_such_file_or_directory ? std::error_code{} : ec;
}

std::error_code check_backup_destination(const fs::path &destination, const FILE_ID_INFO &original) {
    // GetFileAttributesW examines the entry itself, including a dangling symbolic link.
    if (GetFileAttributesW(destination.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const auto error = win_error();
        return error == std::errc::no_such_file_or_directory ? std::error_code{} : error;
    }
    if (!check_path(destination, original))
        return std::make_error_code(std::errc::invalid_argument);
    return std::make_error_code(std::errc::file_exists);
}

struct Baseline {
    std::int64_t size;
    FILE_BASIC_INFO times;
};

std::expected<Baseline, std::error_code> capture_baseline(HANDLE meta) {
    const auto size = length(meta);
    if (!size)
        return std::unexpected(size.error());
    FILE_BASIC_INFO times{};
    if (!GetFileInformationByHandleEx(meta, FileBasicInfo, &times, sizeof(times)))
        return std::unexpected(win_error());
    return Baseline{*size, times};
}

std::error_code check_baseline(HANDLE meta, const Baseline &before) {
    const auto now = capture_baseline(meta);
    if (!now)
        return now.error();
    if (now->size != before.size || now->times.ChangeTime.QuadPart != before.times.ChangeTime.QuadPart ||
        now->times.LastWriteTime.QuadPart != before.times.LastWriteTime.QuadPart)
        return FileError::file_changed;
    return {};
}

struct Snapshot {
    Handle parent;
    Handle captured;
    Handle published;
    FILE_ID_INFO id{};
    fs::path requested_path;

    std::error_code check_name(WriteFailure &failure) const {
        if (published.value == INVALID_HANDLE_VALUE)
            return {};
        if (auto ec = verify_write_path(requested_path, id)) {
            failure.target = WriteTarget::backup;
            failure.backup = BackupState::path_changed;
            return ec;
        }
        return {};
    }
};

// Protect the backup at creation, including temporary bytes in a shared destination directory.
struct SnapshotSecurity {
    alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> token_user{};
    alignas(
        ACL) std::array<std::byte, sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE> acl{};
    SECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};

    std::error_code initialize() noexcept {
        DWORD used{};
        if (!GetTokenInformation(GetCurrentThreadEffectiveToken(), TokenUser, token_user.data(),
                                 static_cast<DWORD>(token_user.size()), &used))
            return win_error();
        auto *sid = reinterpret_cast<const TOKEN_USER *>(token_user.data())->User.Sid;
        auto *access = reinterpret_cast<ACL *>(acl.data());
        if (!InitializeAcl(access, static_cast<DWORD>(acl.size()), ACL_REVISION) ||
            !AddAccessAllowedAce(access, ACL_REVISION, FILE_ALL_ACCESS, sid) ||
            !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
            !SetSecurityDescriptorOwner(&descriptor, sid, FALSE) ||
            !SetSecurityDescriptorDacl(&descriptor, TRUE, access, FALSE) ||
            !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
            return win_error();
        return {};
    }
};

struct PrivateStageDirectory {
    fs::path path;
    fs::path entry;
    Handle directory;

    std::error_code create(HANDLE parent, const fs::path &destination, SnapshotSecurity &security) {
        static std::atomic_uint64_t serial{};
        for (;;) {
            auto name = L".mapped-file-io-backup-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                        std::to_wstring(serial.fetch_add(1));
            path = destination.parent_path() / name;
            if (CompareStringOrdinal(path.c_str(), -1, destination.c_str(), -1, TRUE) == CSTR_EQUAL)
                continue;
            entry = path / L"snapshot";
            // FILE_CREATE returns a handle to the directory we created, with no reopen-by-name race.
            const auto length = static_cast<USHORT>(name.size() * sizeof(wchar_t));
            UNICODE_STRING component{length, length, name.data()};
            OBJECT_ATTRIBUTES attributes{};
            InitializeObjectAttributes(&attributes, &component, OBJ_CASE_INSENSITIVE, parent, &security.descriptor);
            IO_STATUS_BLOCK result{};
            HANDLE created{};
            const auto status = NtCreateFile(&created, FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
                                             &attributes, &result, nullptr, FILE_ATTRIBUTE_NORMAL,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_CREATE,
                                             FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
            if (status >= 0) {
                directory.value = created;
                break;
            }
            const auto error = RtlNtStatusToDosError(status);
            if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS)
                return win_error(error);
        }
        FILE_ATTRIBUTE_TAG_INFO attr{};
        if (!GetFileInformationByHandleEx(directory.value, FileAttributeTagInfo, &attr, sizeof(attr)))
            return win_error();
        if (!(attr.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (attr.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            return FileError::file_changed;
        return {};
    }

    std::error_code remove() noexcept {
        FILE_DISPOSITION_INFO discard{TRUE};
        return SetFileInformationByHandle(directory.value, FileDispositionInfo, &discard, sizeof(discard))
                   ? std::error_code{}
                   : win_error();
    }
};

// The source lock spans publication and the edit. Publish a flushed staging file in the
// destination directory with a write-through rename. A pre-existing name is never replaced.
std::error_code publish_backup(HANDLE source, const fs::path &destination, const Baseline &before,
                               WriteFailure &failure, Snapshot &snapshot, std::vector<std::byte> &buffer) {
    failure.target = WriteTarget::backup_directory;
    failure.stage = WriteStage::backup;
    const auto size = before.size;
    const auto parent = destination.parent_path();
    Handle directory(CreateFileW(parent.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (directory.value == INVALID_HANDLE_VALUE)
        return win_error();
    wchar_t filesystem[32]{};
    if (!GetVolumeInformationByHandleW(directory.value, nullptr, 0, nullptr, nullptr, nullptr, filesystem,
                                       32))
        return win_error();
    if (std::wstring_view(filesystem) != L"NTFS")
        return std::make_error_code(std::errc::operation_not_supported);
    snapshot.parent.value = std::exchange(directory.value, INVALID_HANDLE_VALUE);
    failure.stage = WriteStage::backup_source_flush;
    failure.target = WriteTarget::original;
    if (auto ec = flush(source))
        return ec;
    failure.stage = WriteStage::backup;
    failure.target = WriteTarget::backup;
    buffer.resize(WriteTuning::backup_copy_chunk_bytes);
    SnapshotSecurity security;
    if (auto ec = security.initialize())
        return ec;
    PrivateStageDirectory staging;
    if (auto ec = staging.create(snapshot.parent.value, destination, security)) {
        if (staging.directory.value != INVALID_HANDLE_VALUE)
            failure.cleanup_error = staging.remove();
        return ec;
    }
    const auto &temporary = staging.entry;
    Handle stage(CreateFileW(temporary.c_str(), GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_DELETE, &security.attributes, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    if (stage.value == INVALID_HANDLE_VALUE) {
        const auto error = win_error();
        failure.cleanup_error = staging.remove();
        return error;
    }
    bool moved = false;
    const auto copy = [&]() -> std::error_code {
        for (std::int64_t off = 0; off < size;) {
            const auto n = std::min(static_cast<std::size_t>(size - off), buffer.size());
            auto result = transfer<false>(source, buffer.data(), n, off);
            if (!result.error)
                result = transfer<true>(stage.value, buffer.data(), n, off);
            else
                failure.target = WriteTarget::original;
            if (result.error) {
                const auto failed_at = off + static_cast<std::int64_t>(result.done);
                failure.operation_offset = failed_at;
                failure.failed_range = WriteRange{failed_at, off + static_cast<std::int64_t>(n)};
                return result.error;
            }
            off += static_cast<std::int64_t>(n);
        }
        if (auto ec = flush(stage.value))
            return ec;
        auto id = identity(stage.value);
        if (!id)
            return id.error();
        if (auto ec = verify_write_path(temporary, *id))
            return ec;
        if (auto ec = check_baseline(source, before)) {
            failure.target = WriteTarget::original;
            return ec;
        }
        if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH))
            return win_error();
        moved = true;
        failure.backup = BackupState::published_unconfirmed;
        // Keep the original handle denying writes; the second one also denies rename/delete.
        snapshot.captured.value = std::exchange(stage.value, INVALID_HANDLE_VALUE);
        snapshot.published.value =
            CreateFileW(destination.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (snapshot.published.value == INVALID_HANDLE_VALUE) {
            failure.backup = BackupState::path_changed;
            return win_error();
        }
        const auto observed = identity(snapshot.published.value);
        const auto bytes = length(snapshot.published.value);
        if (!observed || !bytes || !same_file(*observed, *id) || *bytes != size) {
            failure.backup = BackupState::path_changed;
            if (!observed)
                return observed.error();
            if (!bytes)
                return bytes.error();
            return FileError::file_changed;
        }
        snapshot.id = *id;
        failure.backup = BackupState::durable;
        return {};
    };
    const auto ec = copy();
    if (!moved) {
        FILE_DISPOSITION_INFO discard{TRUE};
        Handle cleanup(ReOpenFile(stage.value, DELETE, sharing, 0));
        if (cleanup.value == INVALID_HANDLE_VALUE ||
            !SetFileInformationByHandle(cleanup.value, FileDispositionInfo, &discard, sizeof(discard)))
            failure.cleanup_error = win_error();
    }
    if (stage.value != INVALID_HANDLE_VALUE)
        CloseHandle(std::exchange(stage.value, INVALID_HANDLE_VALUE));
    const auto directory_error = staging.remove();
    if (!failure.cleanup_error)
        failure.cleanup_error = directory_error;
    if (!ec && directory_error) {
        failure.target = WriteTarget::backup_directory;
        return directory_error;
    }
    return ec;
}

[[nodiscard]] constexpr std::size_t atomic_width(std::int64_t offset, std::size_t size) noexcept {
    if (size <= 4 - (static_cast<std::size_t>(offset) & 3))
        return 4;
    if (size <= 8 - (static_cast<std::size_t>(offset) & 7))
        return 8;
    return 0;
}

// Supported native mappings still require lock-free words and compatible alignment.
#if (defined(_M_ARM64) || defined(_M_X64)) && !defined(MAPPED_FILE_IO_DISABLE_ATOMICS)
constexpr bool atomic_supported = std::atomic_ref<std::uint32_t>::is_always_lock_free &&
                                  std::atomic_ref<std::uint64_t>::is_always_lock_free &&
                                  std::atomic_ref<std::uint32_t>::required_alignment <= 4 &&
                                  std::atomic_ref<std::uint64_t>::required_alignment <= 8;
#else
constexpr bool atomic_supported = false;
#endif

template<class Word>
void store_atomic_word(void *address, MappedFileBytes payload, std::size_t within, std::size_t original) noexcept {
    // memmove implicitly creates the scalar object without changing its bytes.
    // A self move permits overlap and is optimized away on our supported targets.
    // The exclusive file lock excludes cooperating accesses during its lifetime.
    auto *word = static_cast<Word *>(std::memmove(address, address, sizeof(Word)));
    const std::atomic_ref<Word> reference(*word);
    static_assert(std::is_trivially_destructible_v<decltype(reference)>);
    Word value = reference.load(std::memory_order_relaxed);
    std::array<std::byte, sizeof(Word)> bytes;
    std::memcpy(bytes.data(), &value, sizeof(value));
    std::ranges::fill(std::span(bytes).subspan(original), std::byte{});
    std::memcpy(bytes.data() + within, payload.data(), payload.size());
    std::memcpy(&value, bytes.data(), sizeof(value));
    reference.store(value, std::memory_order_release);
}

std::error_code resize_file(HANDLE file, std::int64_t from, std::int64_t to, WriteFailure &failure) {
    failure.stage = WriteStage::resize;
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = to;
    if (!SetFileInformationByHandle(file, FileEndOfFileInfo, &eof, sizeof(eof))) {
        const auto error = win_error();
        failure.operation_offset = to;
        auto observed = length(file);
        if (!observed || *observed != from) {
            const auto end = observed.value_or(to);
            record_affected(failure, {std::min(from, end), std::max(from, end)});
            failure.approximate = !observed;
            failure.original_truncated = observed && end < from;
        }
        return error;
    }
    record_affected(failure, {std::min(from, to), std::max(from, to)});
    failure.original_truncated = to < from;
    return {};
}

template<class Work>
std::error_code with_writer(std::string_view name, WriteFailure &failure, Work work) {
    failure.stage = WriteStage::acquire;
    failure.target = WriteTarget::original;
    auto path = fs::absolute(path_from_utf8(name));
    auto file = acquire(path);
    if (!file) return file.error();
    std::lock_guard writer((*file)->writer_mutex);
    auto handle = locked_handle((*file)->anchor.value, GENERIC_READ | GENERIC_WRITE, true);
    if (!handle) return handle.error();
    const auto h = handle->value;
    auto error = as_error_code([&]() -> std::error_code {
        if (auto ec = verify_write_path(path, (*file)->id)) return ec;
        auto before = capture_baseline(h);
        if (!before) return before.error();
        failure.starting_size = before->size;
        auto canonical = fs::canonical(path);
        if (auto ec = verify_write_path(canonical, (*file)->id)) return ec;
        const auto reserved = recovery_path(canonical);
        if (auto ec = check_recovery_file(reserved)) return ec;
        failure.stage = WriteStage::planning;
        Snapshot snapshot;
        auto result = work(h, **file, path, reserved, *before, snapshot);
        const auto edit_target = failure.target;
        const auto backup_error = snapshot.check_name(failure);
        if (result) {
            failure.target = edit_target;
            if (backup_error && !failure.cleanup_error) failure.cleanup_error = backup_error;
            return result;
        }
        if (backup_error) return backup_error;
        failure.stage = WriteStage::flush;
        if (auto ec = flush(h)) return ec;
        failure.original_flushed = true;
        failure.stage = WriteStage::finalization;
        std::int64_t final_size{};
        if (auto ec = check_path(path, (*file)->id, &final_size)) return ec;
        if (final_size != failure.attempted_size) return FileError::file_changed;
        return snapshot.check_name(failure);
    });
    OVERLAPPED op{};
    if (!UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &op)) {
        const auto cleanup = win_error();
        if (!failure.cleanup_error) failure.cleanup_error = cleanup;
        if (!error) {
            failure.stage = WriteStage::finalization;
            error = cleanup;
        }
    }
    return error;
}

// Only an explicitly successful resize can grow the file. Both mappings request
// the current EOF from Windows. Close every gather view before resizing.
std::error_code execute_edits(std::string_view name, const WriteBatch &batch,
                              std::optional<std::string_view> backup, WriteFailure &failure) {
    if (auto ec = batch.error()) return ec;
    if (mapped_guard_active_on_thread()) return std::make_error_code(std::errc::operation_in_progress);
    if (!valid_path_form(name) || (backup && !valid_backup_path_form(*backup)))
        return std::make_error_code(std::errc::invalid_argument);
    const auto requests = batch.requests();
    std::size_t effective{};
    if (auto ec = validate_write_requests(requests, effective, failure)) return ec;
    if (!effective) return {};
    return with_writer(name, failure, [&](HANDLE h, PooledFile &file, const fs::path &path,
            const fs::path &reserved, const Baseline &before, Snapshot &snapshot) -> std::error_code {
        WritePlan plan;
        if (std::ranges::any_of(requests, [](const auto &r) {
                return r.kind != EditKind::overwrite && edit_size(r) != 0;
            })) {
            if (auto ec = plan_mixed_layout(requests, before.size, plan, failure)) return ec;
        } else {
            plan_writes(requests, effective, before.size, plan);
        }
        failure.attempted_size = plan.size;
        auto layout = staged_layout(plan);
        std::vector<std::byte> scratch(layout.dirty);
        const auto threshold = plan.mixed ? tuning::parallel_mixed_bytes : tuning::parallel_overwrite_bytes;
        const auto workers = layout.dirty >= threshold && !layout.pieces().empty() &&
            layout.dirty / layout.pieces().size() >= tuning::minimum_bytes_per_piece ? tuning::staged_workers : 1;
        failure.stage = WriteStage::read_original;
        if (layout.dirty) {
            Mapping source(plan.moves.empty() ? 0 : static_cast<std::size_t>(before.size));
            if (!plan.moves.empty()) {
                // A read-only file handle also prevents mapping teardown from changing write metadata.
                Handle reader(ReOpenFile(h, GENERIC_READ, sharing, 0));
                if (reader.value == INVALID_HANDLE_VALUE) return win_error();
                if (auto ec = source.open(reader.value, false)) return ec;
            }
            if (auto ec = copy_staged_pieces<CopyPhase::gather>(layout, scratch.data(), source.bytes(), workers)) return ec;
            if (auto ec = source.unmap()) return ec;
        }
        if (backup) {
            failure.stage = WriteStage::backup;
            failure.target = WriteTarget::backup_directory;
            snapshot.requested_path = path.parent_path() / path_from_utf8(*backup);
            const auto destination = fs::canonical(snapshot.requested_path.parent_path()) / snapshot.requested_path.filename();
            if (CompareStringOrdinal(reserved.c_str(), -1, destination.c_str(), -1, TRUE) == CSTR_EQUAL)
                return std::make_error_code(std::errc::invalid_argument);
            failure.target = WriteTarget::backup;
            if (auto ec = check_backup_destination(destination, file.id)) return ec;
            if (auto ec = publish_backup(h, destination, before, failure, snapshot, file.backup_buffer)) return ec;
            if (auto ec = snapshot.check_name(failure)) return ec;
        }
        failure.target = WriteTarget::original;
        failure.stage = WriteStage::planning;
        if (auto ec = verify_write_path(path, file.id)) return ec;
        if (auto ec = check_baseline(h, before)) return ec;
        if (plan.size > before.size) {
            if (auto ec = resize_file(h, before.size, plan.size, failure)) return ec;
        }
        if (layout.dirty) {
            Mapping destination(static_cast<std::size_t>(std::max(plan.size, before.size)));
            failure.stage = WriteStage::write;
            if (auto ec = destination.open(h, true)) return ec;
            for (const auto &piece : layout.pieces())
                record_affected(failure, {static_cast<std::int64_t>(piece.output),
                                          static_cast<std::int64_t>(piece.output + piece.size)});
            if (plan.size > before.size) {
                auto zero = [&]() noexcept {
                    std::memset(destination.bytes().data() + before.size, 0,
                                static_cast<std::size_t>(plan.size - before.size));
                };
                if (!guarded_mapped_access(destination.bytes(), zero)) return FileError::file_changed;
            }
            if (auto ec = copy_staged_pieces<CopyPhase::publish>(layout, scratch.data(), destination.bytes(), workers)) {
                failure.approximate = true;
                return ec;
            }
            failure.stage = WriteStage::writeback;
            if (!FlushViewOfFile(destination.bytes().data(), destination.bytes().size())) return win_error();
            if (auto ec = destination.unmap()) return ec;
        }
        if (plan.size < before.size) {
            auto size = length(h);
            if (!size) return size.error();
            if (*size != before.size) return FileError::file_changed;
            return resize_file(h, before.size, plan.size, failure);
        }
        return {};
    });
}

} // namespace

std::error_code run(
        std::string_view path, const ReadBatch &batch, ReadHint hint) noexcept {
    if (auto error = batch.error()) return error;
    return as_error_code([&]() -> std::error_code {
        if (mapped_guard_active_on_thread()) return std::make_error_code(std::errc::operation_in_progress);
        if (!valid_path_form(path) || (hint != ReadHint::none && hint != ReadHint::compute_heavy))
            return std::make_error_code(std::errc::invalid_argument);
        for (const auto &job : batch.requests())
            if (!job || !job->valid()) return std::make_error_code(std::errc::invalid_argument);
        if (batch.requests().empty()) return {};
        return read_jobs(path, batch.requests(), hint);
    });
}

std::error_code run(
        std::string_view path, const WriteBatch &batch,
        std::optional<std::string_view> backup, WriteFailure *out) noexcept {
    WriteFailure failure;
    if (backup) failure.backup = BackupState::not_published;
    failure.cause = as_error_code([&] { return execute_edits(path, batch, backup, failure); });
    if (out) *out = failure.cause ? failure : WriteFailure{};
    return failure.cause && failure.original_may_have_changed ? make_error_code(FileError::partial_write) : failure.cause;
}

std::error_code atomic_overwrite(
        std::string_view path, MappedFileBytes payload, std::int64_t offset) noexcept {
    if (mapped_guard_active_on_thread()) return std::make_error_code(std::errc::operation_in_progress);
    if (!valid_path_form(path) || offset < 0 || payload.size() > 8)
        return std::make_error_code(std::errc::invalid_argument);
    if (payload.empty()) return {};
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    if (payload.size() > static_cast<std::uint64_t>(maximum - offset))
        return std::make_error_code(std::errc::value_too_large);
    const auto width = static_cast<std::int64_t>(atomic_width(offset, payload.size()));
    if (!width) return std::make_error_code(std::errc::invalid_argument);
    const auto base = offset - offset % width;
    if (base > maximum - width) return std::make_error_code(std::errc::value_too_large);
    WriteFailure failure;
    failure.cause = as_error_code([&] {
        return with_writer(path, failure, [&](HANDLE h, PooledFile &file, const fs::path &name,
                const fs::path &, const Baseline &before, Snapshot &) -> std::error_code {
            if constexpr (!atomic_supported) return std::make_error_code(std::errc::operation_not_supported);
            std::array<std::byte, 8> saved{};
            std::memcpy(saved.data(), payload.data(), payload.size());
            const auto end = base + width;
            const auto size = std::max(before.size, end);
            failure.attempted_size = size;
            if (auto ec = verify_write_path(name, file.id)) return ec;
            if (auto ec = check_baseline(h, before)) return ec;
            if (size > before.size) {
                if (auto ec = resize_file(h, before.size, size, failure)) return ec;
            }
            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            const auto start = std::min(base, before.size);
            const auto mapped_offset = start - start % info.dwAllocationGranularity;
            Mapping view(static_cast<std::size_t>(end - mapped_offset), static_cast<std::uint64_t>(mapped_offset));
            if (auto ec = view.open(h, true)) return ec;
            auto *word = view.bytes().data() + (base - mapped_offset);
#ifdef MAPPED_FILE_IO_TEST_ATOMIC_HOOKS
            if (const int error = testing::atomic_checkpoint(0, false))
                return {error, std::generic_category()};
#endif
            record_affected(failure, {base, end});
            auto store = [&]() noexcept {
                if (base > before.size)
                    std::memset(view.bytes().data() + (before.size - mapped_offset), 0,
                                static_cast<std::size_t>(base - before.size));
                const auto bytes = std::span(saved).first(payload.size());
                const auto within = static_cast<std::size_t>(offset - base);
                const auto original = static_cast<std::size_t>(std::clamp<std::int64_t>(before.size - base, 0, width));
                if (width == 4) store_atomic_word<std::uint32_t>(word, bytes, within, original);
                else store_atomic_word<std::uint64_t>(word, bytes, within, original);
            };
            if (!guarded_mapped_access(view.bytes(), store)) return FileError::file_changed;
#ifdef MAPPED_FILE_IO_TEST_ATOMIC_HOOKS
            if (const int error = testing::atomic_checkpoint(0, true))
                return {error, std::generic_category()};
#endif
            auto *first = size > before.size ? view.bytes().data() + (start - mapped_offset) : word;
            if (!FlushViewOfFile(first, static_cast<SIZE_T>(word + width - first))) return win_error();
            return view.unmap();
        });
    });
    return failure.cause && failure.original_may_have_changed ? make_error_code(FileError::partial_write) : failure.cause;
}

} // namespace mapped_file_io

#ifdef MAPPED_FILE_IO_TEST_ACCESS
#include MAPPED_FILE_IO_TEST_ACCESS
#endif
