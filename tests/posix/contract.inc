#undef fsync
#undef mmap
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include <sys/mman.h>
#include <unistd.h>
extern "C" int test_fsync(int);
extern "C" void *test_mmap(void *, size_t, int, int, int, off_t);
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "fixture.hpp"
#include "../mixed_model.hpp"

#include <random>
#ifdef __APPLE__
#include <mach/vm_page_size.h>
#endif

template <class Batch, class... Args>
std::error_code submit_and_clear(std::string_view path, Batch &batch, Args &&...args) {
    auto error = run(path, batch, std::forward<Args>(args)...);
    batch.clear();
    return error;
}
namespace {
enum class FailMap { none, scratch, target };
thread_local FailMap fail_map = FailMap::none;
struct FlushProbe {
    struct stat original{};
    unsigned calls{};
};
thread_local FlushProbe *flush_probe = nullptr;
} // namespace

extern "C" int test_fsync(int fd) {
    if (flush_probe) {
        struct stat target{};
        if (::fstat(fd, &target) == 0 && target.st_ino == flush_probe->original.st_ino &&
            target.st_dev == flush_probe->original.st_dev && ++flush_probe->calls == 2) {
            errno = EIO;
            return -1;
        }
    }
    return ::fsync(fd);
}

extern "C" void *test_mmap(void *addr, std::size_t len, int prot, int flags, int fd, off_t offset) {
    if (fail_map == FailMap::scratch && (flags & MAP_ANONYMOUS)) {
        fail_map = FailMap::none;
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if (fail_map == FailMap::target && (flags & MAP_SHARED) && (prot & PROT_WRITE)) {
        fail_map = FailMap::none;
        errno = EBADF;
        return MAP_FAILED;
    }
    return ::mmap(addr, len, prot, flags, fd, offset);
}

namespace {
using fixture::Buffer;
using fixture::require;
using fixture::write_file;
namespace fs = std::filesystem;

std::error_code test_overwrite(std::string_view path, MappedFileBytes bytes, std::int64_t offset) {
    WriteBatch writes;
    writes.overwrite(offset, bytes);
    return run(path, writes);
}

// Exercise the same catch path as a failed native thread creation.
thread_local std::size_t fail_worker = 0;
void test_before_worker_launch(std::size_t index) {
    if (index == fail_worker)
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
}

void worker_fallback(std::size_t team) {
    std::array<std::thread::id, 4> ids{};
    run_workers(4, [&](std::size_t part, std::size_t count) noexcept {
        require(count == team, "use all available workers");
        ids[part] = std::this_thread::get_id();
        run_workers(4, [&](std::size_t inner, std::size_t n) noexcept {
            require(inner == 0 && n == 1 && ids[part] == std::this_thread::get_id(),
                    "nested work stays inline");
        });
    });
    for (std::size_t i = 0; i < team; ++i) {
        require(ids[i] != std::thread::id{}, "started worker ran");
        for (std::size_t j = 0; j < i; ++j)
            require(ids[i] != ids[j], "distinct worker threads");
    }
    { // Only static partitioning remains in this backend.
        std::array<std::atomic_uint, 37> seen{};
        for_each_job(seen.size(), 4, [&](std::size_t i, std::size_t) noexcept { ++seen[i]; });
        require(std::ranges::all_of(seen, [](auto &n) { return n.load() == 1; }), "every job executed once");
    }
}

void pool_contention_and_reuse() {
    std::array<std::thread::id, 4> before{}, after{};
    const auto capture = [&](auto &ids) {
        run_workers(ids.size(), [&](std::size_t i, std::size_t count) noexcept {
            require(count == ids.size(), "full pool available");
            ids[i] = std::this_thread::get_id();
        });
    };
    capture(before);
    std::atomic_uint held{0};
    std::atomic_bool release{false};
    std::thread first([&] {
        run_workers(2, [&](std::size_t, std::size_t count) noexcept {
            require(count == 2, "first caller borrows one helper");
            held.fetch_add(1);
            release.wait(false);
        });
    });
    while (held.load() != 2)
        std::this_thread::yield();
    std::thread second([&] {
        run_workers(4, [&](std::size_t, std::size_t count) noexcept {
            require(count == 3, "second caller borrows the two free helpers");
            held.fetch_add(1);
            release.wait(false);
        });
    });
    while (held.load() != 5)
        std::this_thread::yield();
    run_workers(4, [](std::size_t i, std::size_t count) noexcept {
        require(count == 1 && i == 0, "busy pool permits caller-only progress");
    });
    release.store(true);
    release.notify_all();
    first.join();
    second.join();
    capture(after);
    require(before == after, "all helpers reused after overlapping submissions");
}

void pool_signal_masks() {
    sigset_t bus{}, saved{};
    sigemptyset(&bus);
    sigaddset(&bus, SIGBUS);
    require(::pthread_sigmask(SIG_BLOCK, &bus, &saved) == 0, "save caller mask");
    for (const bool blocked : {true, false, true}) {
        require(::pthread_sigmask(blocked ? SIG_BLOCK : SIG_UNBLOCK, &bus, nullptr) == 0, "set caller mask");
        run_workers(4, [&](std::size_t, std::size_t count) noexcept {
            sigset_t actual{};
            require(count == std::min<std::size_t>(4, tuning::max_workers) &&
                        ::pthread_sigmask(SIG_SETMASK, nullptr, &actual) == 0 &&
                        sigismember(&actual, SIGBUS) == static_cast<int>(blocked),
                    "reused worker has submitter mask");
        });
    }
    require(::pthread_sigmask(SIG_SETMASK, &saved, nullptr) == 0, "restore caller mask");
}

std::error_code byte_at(MappedFileBytes bytes, std::size_t index, std::byte &out) noexcept {
    if (index >= bytes.size())
        return FileError::unexpected_eof;
    out = bytes[index];
    return {};
}
Buffer reopen(const fs::path &path) {
    const auto length = fs::file_size(path);
    require(std::in_range<std::size_t>(length), "fixture fits process address space");
    Buffer bytes(static_cast<std::size_t>(length));
    std::ifstream input(path, std::ios::binary);
    require(
        bool(input.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()))),
        "reopen fixture");
    return bytes;
}
enum class Action { none, shrink_read, shrink_publish, shrink_within_page };
std::atomic<Action> hook_action{Action::none};
std::atomic_int guards{}, faults{};
int truncate_fd = -1;
std::size_t page_size{};
void mapped_test_before_access() noexcept {
    const int index = ++guards;
    if (hook_action == Action::shrink_read && index == 1) {
        if (::ftruncate(truncate_fd, static_cast<off_t>(page_size)) != 0)
            ::_exit(111);
    }
    if (hook_action == Action::shrink_publish && index == 2) {
        if (::ftruncate(truncate_fd, 0) != 0)
            ::_exit(112);
    }
    if (hook_action == Action::shrink_within_page && index == 2) {
        if (::ftruncate(truncate_fd, 10) != 0)
            ::_exit(113);
    }
}
void mapped_test_after_fault() noexcept { ++faults; }

void same_page_write_truncation(const fs::path &dir) {
    WriteBatch writes;

    const auto path = (dir / "same-page-shrink").string();
    const auto original = fixture::pattern(100);
    const Buffer marker{std::byte{9}};
    for (const bool planned_shrink : {false, true}) {
        write_file(path, original);
        {
            writes.overwrite(50, marker);
        }
        if (planned_shrink) {
            writes.erase(90, 10);
        }
        truncate_fd = ::open(path.c_str(), O_RDWR);
        require(truncate_fd >= 0, "open same-page shrink fixture");
        guards = 0;
        hook_action = Action::shrink_within_page;
        WriteFailure failure;
        const auto error = submit_and_clear(path, writes, std::nullopt, &failure);
        hook_action = Action::none;
        require(::close(truncate_fd) == 0 && guards == 2 && error == FileError::partial_write &&
                    failure.cause == FileError::file_changed && failure.original_may_have_changed &&
                    failure.approximate && std::ranges::equal(reopen(path), std::span(original).first(10)),
                "same-page truncation is reported without replay or regrowth");
    }
}

void queued_read_teams(const fs::path &dir) {
    ReadBatch reads;

    const auto path = (dir / "read-teams").string();
    const auto input = fixture::pattern(17);
    write_file(path, input);
    for (const std::size_t jobs : {1U, 2U, 3U, 4U, 15U, 16U, 17U}) {
        for (const bool heavy : {true, false}) {
            Buffer output(jobs);
            for (std::size_t i = 0; i < jobs; ++i) {
                reads.add(byte_at, i, output[i]);
            }
            guards = 0;
            const auto error =
                heavy ? submit_and_clear(path, reads, ReadHint::compute_heavy) : submit_and_clear(path, reads);
            const auto workers = jobs >= (heavy ? 2U : 16U) ? std::min(jobs, tuning::max_read_workers) : 1;
            require(!error && std::cmp_equal(guards.load(), workers) &&
                        std::ranges::equal(output, std::span(input).first(jobs)),
                    "guard count and output for this submission");
        }
    }
    require(!submit_and_clear(path, reads, ReadHint::compute_heavy) && guards == 4,
            "empty queue adds no guards");
}

void parallel_validation(const fs::path &dir) {
    WriteBatch writes;

    const auto path = (dir / "validation").string();
    const Buffer original{std::byte{17}};
    write_file(path, original);
    const auto max_offset = std::numeric_limits<std::int64_t>::max();
    for (std::size_t i = 0; i < 8192; ++i) {
        const auto offset = i == 1 ? max_offset : (i == 8191 ? -1 : 0);
        const auto payload = i == 1 ? MappedFileBytes(original) : MappedFileBytes{};
        {
            writes.overwrite(offset, payload);
        }
    }
    WriteFailure failure;
    require(submit_and_clear(path, writes, std::nullopt, &failure) == std::errc::value_too_large &&
                failure.request_index == 1 && !failure.original_may_have_changed && reopen(path) == original,
            "first parallel validation error before original mutation");
}

void staged_paths(const fs::path &dir, std::size_t workers) {
    WriteBatch writes;

    const std::string path = (dir / "large").string();
    Buffer expected = fixture::pattern(4 * 1024 * 1024 + 8192);
    Buffer payload = fixture::pattern(expected.size(), 0, 73);
    write_file(path, expected);
    {
        writes.overwrite(0, payload);
    }
    guards = 0;
    require(!submit_and_clear(path, writes) && reopen(path) == payload, "large staged overwrite");
    const auto expected_workers =
        payload.size() >= tuning::parallel_overwrite_bytes && payload.size() >= tuning::minimum_bytes_per_piece
            ? std::min(workers, tuning::staged_workers)
            : 1;
    require(guards == static_cast<int>(2 * expected_workers), "available workers gathered and published");
    expected = payload;
    // Grow, move a long tail, and patch a byte in original coordinates.
    const Buffer insert{std::byte{25}, std::byte{26}};
    {
        writes.insert(15, insert);
        writes.overwrite(127, std::span(insert).first(1));
    }
    expected[127] = insert[0];
    expected.insert(expected.begin() + 15, insert.begin(), insert.end());
    require(!submit_and_clear(path, writes) && reopen(path) == expected, "mixed growth and shifted overwrite");

    {
        writes.overwrite(0, insert);
        writes.overwrite(1, insert);
    }
    guards = 0;
    require(!submit_and_clear(path, writes) && guards == 2, "overlapping edits use mapped gather and publish");
    expected[0] = expected[1] = insert[0];
    expected[2] = insert[1];
    require(reopen(path) == expected, "mapped overlaps preserve order");

    truncate_fd = ::open(path.c_str(), O_RDWR);
    {
        require(truncate_fd >= 0, "arm mapped publication failure");
        writes.overwrite(static_cast<std::int64_t>(page_size), insert);
    }
    WriteFailure failure;
    guards = 0;
    hook_action = Action::shrink_publish;
    const auto error = submit_and_clear(path, writes, std::nullopt, &failure);
    hook_action = Action::none;
    require(error == FileError::partial_write && failure.cause == FileError::file_changed &&
                failure.original_may_have_changed && failure.stage == WriteStage::write && guards == 2 &&
                fs::file_size(path) == 0,
            "publication fault reported without replay");
    require(!submit_and_clear(path, writes) && ::close(truncate_fd) == 0, "faulted submission consumed");
}

void mapped_setup_failures(const fs::path &dir) {
    WriteBatch writes;

    const auto path = (dir / "setup").string();
    const auto original = fixture::pattern(32);
    write_file(path, original);
    for (auto point : {FailMap::scratch, FailMap::target}) {
        {
            writes.insert(0, original);
        }
        fail_map = point;
        WriteFailure failure;
        const auto error = submit_and_clear(path, writes, std::nullopt, &failure);
        const auto expected =
            point == FailMap::scratch ? std::errc::not_enough_memory : std::errc::bad_file_descriptor;
        require(fail_map == FailMap::none && error == expected && failure.cause == expected &&
                    !failure.original_may_have_changed && reopen(path) == original,
                "kernel mapping error propagated before resize or publication");
    }
    require(!test_overwrite(path, original, 32) && fs::file_size(path) == 64,
            "mapped write after rejected setup");
}

void large_staging(const fs::path &dir) {
    WriteBatch writes;

    constexpr std::size_t tail = 64 * 1024 * 1024;
    const auto path = (dir / "large-tail").string();
    const Buffer marker{std::byte{72}};
    write_file(path, marker);
    fs::resize_file(path, tail);
    require(!test_overwrite(path, marker, tail - 1), "mark end of sparse fixture");
    {
        writes.insert(0, marker);
        require(!submit_and_clear(path, writes), "stage more than 64 MiB");
    }
    std::ifstream file(path, std::ios::binary);
    require(fs::file_size(path) == tail + 1 && file.get() == 72 && file.get() == 72,
            "reopened prefix and size");
    std::array<char, 16384> block{};
    std::size_t remaining = tail - 2;
    while (remaining > 0) {
        const auto n = std::min(remaining, block.size());
        require(bool(file.read(block.data(), static_cast<std::streamsize>(n))) &&
                    std::ranges::all_of(std::span(block).first(n), [](char c) { return c == 0; }),
                "entire shifted tail");
        remaining -= n;
    }
    require(file.get() == 72, "reopened last byte");
}

void mapped_resize_and_holes(const fs::path &dir) {
    WriteBatch writes;

    const auto path = (dir / "resize").string();
    const Buffer marker{std::byte{7}};
    Buffer expected(16, std::byte{99});
    write_file(path, expected);
    {
        writes.overwrite(18, marker);
        writes.erase(0, 8);
        require(!submit_and_clear(path, writes), "mixed shrink translates hole into existing original bytes");
    }
    expected.resize(8);
    expected.resize(10, std::byte{});
    expected.push_back(marker.front());
    require(reopen(path) == expected, "translated hole zeroed");
    {
        writes.erase(0, expected.size());
        require(!submit_and_clear(path, writes), "erase entire file without mapping a zero length");
        require(fs::file_size(path) == 0, "erase entire file without mapping a zero length");
    }
    {
        writes.overwrite(3, marker);
        require(!submit_and_clear(path, writes), "grow empty file");
        require(reopen(path) == Buffer{std::byte{}, std::byte{}, std::byte{}, marker.front()},
                "grow empty file");
    }
}

void replay(const fs::path &dir) {
    ReadBatch reads;

    const std::string path = (dir / "shrink").string();
    write_file(path, fixture::pattern(page_size * 3));
    truncate_fd = ::open(path.c_str(), O_RDWR);
    require(truncate_fd >= 0, "independent truncate descriptor");
    std::array<std::size_t, 12> lengths{};
    const auto last = [](MappedFileBytes data, std::size_t &length) noexcept -> std::error_code {
        length = data.size();
        const volatile std::byte value = data.back();
        (void)value;
        return {};
    };
    for (auto &length : lengths) {
        reads.add(last, length);
    }
    guards = 0;
    faults = 0;
    hook_action = Action::shrink_read;
    const auto error = submit_and_clear(path, reads, ReadHint::compute_heavy);
    hook_action = Action::none;
    require(!error && faults == 1 && guards == 8 &&
                std::ranges::all_of(lengths, [](auto n) { return n == page_size; }),
            "whole read submission replayed with smaller span");
    require(::close(truncate_fd) == 0, "close truncate descriptor");
}

struct ReadGate {
    std::atomic_bool entered{false};
    std::atomic_bool release{false};
};
void locking(const fs::path &dir) {
    const auto path = (dir / "lock").string();
    write_file(path, fixture::pattern(64));
    const auto wait = [](MappedFileBytes, ReadGate &gate) noexcept -> std::error_code {
        gate.entered = true;
        while (!gate.release.load())
            std::this_thread::yield();
        return {};
    };
    ReadGate a, b;
    ReadBatch reads, second_reads;
    {
        reads.add(wait, a);
    }
    std::thread first([&] { require(!run(path, reads), "first read completed"); });
    while (!a.entered.load())
        std::this_thread::yield();
    {
        second_reads.add(wait, b);
    }
    std::thread second([&] { require(!run(path, second_reads), "second read completed"); });
    while (!b.entered.load())
        std::this_thread::yield();
    const int independent = ::open(path.c_str(), O_RDWR);
    require(independent >= 0, "independent lock fd");
    const auto writer_blocked = [&] {
        struct flock range{};
        range.l_type = F_WRLCK;
        range.l_whence = SEEK_SET;
        return ::fcntl(independent, F_OFD_SETLK, &range) == -1 && (errno == EAGAIN || errno == EACCES);
    };
    require(writer_blocked(), "OFD writer excluded");
    a.release = true;
    first.join();
    require(writer_blocked(), "remaining reader still owns shared OFD lock");
    Buffer marker(4, std::byte{91});
    const auto before = reopen(path);
    std::atomic_bool started{false}, finished{false};
    std::thread writer([&] {
        started = true;
        const auto error = atomic_overwrite(path, marker, 8);
        require(atomic_supported ? !error : error == std::errc::operation_not_supported, "atomic result");
        finished = true;
    });
    while (!started.load())
        std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    require(!finished.load() && reopen(path) == before, "atomic writer waits for read");
    b.release = true;
    second.join();
    writer.join();
    auto after = before;
    if (atomic_supported)
        std::ranges::copy(marker, after.begin() + 8);
    require(reopen(path) == after && ::close(independent) == 0, "atomic neighbors preserved");
}

void retired_descriptor(const fs::path &dir) {
    const auto path = dir / "retired";
    write_file(path, Buffer{std::byte{1}});
    const int probe = ::open(path.c_str(), O_RDWR);
    require(probe >= 0, "open independent lock probe");
    struct flock range{};
    range.l_type = F_WRLCK;
    range.l_whence = SEEK_SET;
    {
        auto first = FilePool::shared().acquire(path);
        require(first && !set_file_lock(first->fd(), F_RDLCK), "lock descriptor to retire");
        {
            auto second = FilePool::shared().acquire(path);
            require(second && first->fd() == second->fd(), "two leases on locked descriptor");
            second->retire();
        }
        require(::fcntl(probe, F_OFD_SETLK, &range) == -1 && (errno == EAGAIN || errno == EACCES),
                "surviving lease keeps retired descriptor open");
    }
    require(::fcntl(probe, F_OFD_SETLK, &range) == 0, "last borrower released retired OFD lock");
    require(::close(probe) == 0, "close probe");
}

void final_flush_failure(const fs::path &dir, const fs::path &backup_dir) {
    WriteBatch writes;

    const auto path = (dir / "flush-source").string();
    const auto backup = (backup_dir / "flush-before").string();
    const auto before = fixture::pattern(83);
    const auto payload = fixture::pattern(7, 0, 17);
    auto after = before;
    after.insert(after.begin() + 13, payload.begin(), payload.end());
    write_file(path, before);
    FlushProbe probe;
    {
        require(::stat(path.c_str(), &probe.original) == 0, "prepare final flush failure");
        writes.insert(13, payload);
    }
    WriteFailure failure;
    flush_probe = &probe;
    const auto error = submit_and_clear(path, writes, backup, &failure);
    flush_probe = nullptr;
    require(probe.calls == 2 && error == FileError::partial_write && failure.cause == std::errc::io_error &&
                failure.stage == WriteStage::flush && failure.target == WriteTarget::original &&
                failure.original_may_have_changed && !failure.original_flushed &&
                failure.backup == BackupState::durable,
            "final original fsync error preserves durable backup status");
    require(reopen(backup) == before && reopen(path) == after, "reopen both files after failed flush");
    require(!submit_and_clear(path, writes) && reopen(path) == after, "failed insertion consumed exactly once");
}

void mixed_write_boundaries(const fs::path &dir, std::size_t workers) {
    WriteBatch writes;

    const auto path = (dir / "mixed-boundaries").string();
    std::minstd_rand rng(94119);
    for (const auto boundary : {page_size, tuning::parallel_mixed_bytes}) {
        for (const auto dirty : {boundary - 1, boundary, boundary + 1}) {
            const auto prefix = static_cast<std::size_t>(1 + rng() % 48);
            const auto insert_size = 32 + rng() % 32;
            const auto inserted = fixture::pattern(insert_size, 0, rng());
            const auto erased = static_cast<std::size_t>(1 + rng() % 16);
            const auto patch = fixture::pattern(13, 0, rng());
            const auto original = fixture::pattern(prefix + dirty - inserted.size() + erased, 0, rng());
            const auto at = static_cast<std::int64_t>(prefix);
            const auto mid = at + static_cast<std::int64_t>(dirty / 2 + rng() % 7);
            const auto tail = at + static_cast<std::int64_t>(3 * dirty / 4);
            const std::array<WriteRequest, 3> commands{{{EditKind::overwrite, mid, patch, 0},
                                                        {EditKind::erase, tail, {}, erased},
                                                        {EditKind::insert, at, inserted, 0}}};
            // The net shift stays positive even after the erase, so every byte after prefix moves or is new.
            const auto expected = fixture::mixed_model(
                {reinterpret_cast<const char *>(original.data()), original.size()}, commands);
            write_file(path, original);
            {
                writes.overwrite(mid, patch);
                writes.erase(tail, erased);
                writes.insert(at, inserted);
            }
            guards = 0;
            require(!submit_and_clear(path, writes) &&
                        std::ranges::equal(reopen(path), std::as_bytes(std::span(expected))),
                    "mixed boundary bytes and length match independent model");
            const auto team =
                dirty >= tuning::parallel_mixed_bytes ? std::min(workers, tuning::staged_workers) : 1;
            require(std::cmp_equal(guards.load(), 2 * team), "worker count at dirty-byte boundary");
        }
    }
}

} // namespace

int run_fixture(int argc, char **argv) {
    fixture::TempDirectory temp(argc > 1 ? argv[1] : std::filesystem::temp_directory_path());
#ifdef __APPLE__
    page_size = vm_kernel_page_size;
#else
    page_size = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
#endif
    std::optional<fixture::TempDirectory> backup;
    if (argc > 2)
        backup.emplace(argv[2]);
    // Grow the same pool progressively. A failed launch at each limit must be
    // retried on a later submission when thread creation becomes possible.
    for (std::size_t workers = 1; workers <= std::min<std::size_t>(4, tuning::max_workers); ++workers) {
        fail_worker = workers;
        worker_fallback(workers);
        parallel_validation(temp.path);
        staged_paths(temp.path, workers);
        if (workers == 1 || workers == 4)
            mixed_write_boundaries(temp.path, workers);
    }
    fail_worker = 0;
    if constexpr (tuning::max_workers >= 4)
        pool_contention_and_reuse();
    pool_signal_masks();
    same_page_write_truncation(temp.path);
    queued_read_teams(temp.path);
    mapped_setup_failures(temp.path);
    mapped_resize_and_holes(temp.path);
    large_staging(temp.path);
    replay(temp.path);
    locking(temp.path);
    retired_descriptor(temp.path);
    final_flush_failure(temp.path, backup ? backup->path : temp.path);

    return 0;
}

namespace mapped_file_io::testing {
void before_worker_launch(std::size_t index) { ::test_before_worker_launch(index); }
void before_access() noexcept { ::mapped_test_before_access(); }
void after_fault() noexcept { ::mapped_test_after_fault(); }
} // namespace mapped_file_io::testing
