#undef pread
#undef pwrite
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include <atomic>
#include <new>
#include <cstdlib>
#include <cstdio>
#include <unistd.h>
namespace allocation_probe {
std::atomic<bool> enabled{false};
std::atomic<std::size_t> calls{0}, failures{0}, aligned_live{0};
std::size_t fail_at = 0;
bool fail() {
    if (!enabled)
        return false;
    auto n = ++calls;
    if (fail_at && n == fail_at) {
        ++failures;
        return true;
    }
    return false;
}
void start(std::size_t fail = 0) {
    calls = 0;
    failures = 0;
    fail_at = fail;
    enabled = true;
}
void stop() { enabled = false; }
} // namespace allocation_probe
void *operator new(std::size_t n) {
    if (allocation_probe::fail())
        throw std::bad_alloc();
    if (void *p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void *operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
void *operator new(std::size_t n, std::align_val_t a) {
    if (allocation_probe::fail())
        throw std::bad_alloc();
    void *p = nullptr;
    if (posix_memalign(&p, static_cast<std::size_t>(a), n ? n : 1))
        throw std::bad_alloc();
    ++allocation_probe::aligned_live;
    return p;
}
void *operator new[](std::size_t n, std::align_val_t a) { return ::operator new(n, a); }
void operator delete(void *p, std::align_val_t) noexcept {
    if (p)
        --allocation_probe::aligned_live;
    std::free(p);
}
void operator delete[](void *p, std::align_val_t a) noexcept { ::operator delete(p, a); }
void operator delete(void *p, std::size_t, std::align_val_t a) noexcept { ::operator delete(p, a); }
void operator delete[](void *p, std::size_t, std::align_val_t a) noexcept { ::operator delete(p, a); }
extern "C" ssize_t intercepted_pread(int, void *, size_t, off_t);
extern "C" ssize_t intercepted_pwrite(int, const void *, size_t, off_t);
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "fixture.hpp"
using fixture::Buffer;
using fixture::require;
namespace fs = std::filesystem;
static std::atomic<bool> fail_source_read{false};
static int failed_source = -1, watched_backup = -1;
static std::atomic<unsigned> watched_writes{0};
extern "C" ssize_t intercepted_pwrite(int fd, const void *data, size_t count, off_t at) {
    if (fail_source_read && fd == watched_backup)
        ++watched_writes;
    return ::pwrite(fd, data, count, at);
}
static std::atomic<bool> backup_barrier{false};
static std::atomic<int> arrived{0};
static int source_one = -1, source_two = -1;
extern "C" ssize_t intercepted_pread(int fd, void *data, size_t count, off_t at) {
    if (fail_source_read && fd == failed_source) {
        if (at == 0)
            return ::pread(fd, data, std::min(count, std::size_t{17}), at);
        errno = EIO;
        return -1;
    }
    auto result = ::pread(fd, data, count, at);
    if (result > 0 && at == 0 && backup_barrier && (fd == source_one || fd == source_two)) {
        ++arrived;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (arrived < 2) {
            if (std::chrono::steady_clock::now() > until)
                std::abort();
            std::this_thread::yield();
        }
    }
    return result;
}
static_assert(std::is_same_v<ReadJobs, std::span<const std::unique_ptr<detail::ReadJob>>>);
static_assert(std::is_same_v<decltype(std::declval<const ReadBatch &>().requests()), ReadJobs>);
static_assert(std::is_nothrow_move_constructible_v<ReadBatch> && std::is_nothrow_move_assignable_v<ReadBatch>);
static_assert(!std::is_copy_constructible_v<ReadBatch>);
struct Capture {
    int *live, *calls;
    int marker = 12345;
    Capture(int &l, int &c) : live(&l), calls(&c) { ++*live; }
    Capture(const Capture &o) : live(o.live), calls(o.calls) { ++*live; }
    Capture(Capture &&) = delete;
    ~Capture() {
        require(marker == 12345, "capture intact at destruction");
        --*live;
    }
    std::error_code operator()(MappedFileBytes) noexcept {
        ++*calls;
        return {};
    }
};
template <class T>
concept OrdinaryJobNew = requires(T &t) { new detail::BoundReadJob<T>(t); };
static_assert(!OrdinaryJobNew<Capture>);
struct alignas(4096) LargeCapture {
    std::array<std::byte, 9000> payload{};
    int *calls;
    std::error_code operator()(MappedFileBytes) noexcept {
        if (reinterpret_cast<std::uintptr_t>(this) % alignof(LargeCapture) ||
            payload.front() != std::byte{77} || payload.back() != std::byte{77})
            return std::make_error_code(std::errc::io_error);
        ++*calls;
        return {};
    }
};
struct Tracker {
    int *live;
    explicit Tracker(int &l) : live(&l) { ++*live; }
    Tracker(const Tracker &t) : live(t.live) { ++*live; }
    ~Tracker() { --*live; }
};
struct Throws {
    Tracker tracker;
    bool throw_copy = true;
    explicit Throws(int &live) : tracker(live) {}
    Throws(const Throws &o) : tracker(o.tracker), throw_copy(o.throw_copy) {
        if (throw_copy)
            throw 123;
    }
    std::error_code operator()(MappedFileBytes) noexcept { return {}; }
};
void jobs() {
    const auto initial_blocks = allocation_probe::aligned_live.load();
    {
        int live = 0, calls = 0;
        Capture capture(live, calls);
        ReadBatch source;
        source.add(capture);
        auto *first = source.requests()[0].get();
        for (int i = 1; i < 300; ++i)
            source.add(capture);
        require(!source.error() && live == 301 && source.requests()[0].get() == first,
                "growth preserves callable addresses");
        ReadBatch moved(std::move(source));
        require(moved.requests()[0].get() == first, "move construction stable addresses");
        source.clear();
        source.add(capture);
        require(live == 302, "moved-from reuse");
        ReadBatch destination;
        destination.add(capture);
        require(live == 303, "nonempty move target");
        destination = std::move(moved);
        require(live == 302 && destination.requests()[0].get() == first,
                "move assignment destroys old captures before arena release");
        moved.clear();
        moved.add(capture);
        require(live == 303, "move-assigned source reuse");
        for (const auto &job : destination.requests())
            require(!job->invoke({}), "invoke retained captures");
        require(calls == 300, "all retained jobs called");
        destination.clear();
        source.clear();
        moved.clear();
        require(live == 1, "clear destroys every capture");
        destination.reserve(300);
        for (unsigned round = 0; round < 20; ++round) {
            allocation_probe::start(1);
            for (unsigned j = 0; j < 300; ++j)
                destination.add(capture);
            destination.clear();
            allocation_probe::stop();
            require(!destination.error() && allocation_probe::calls == 0 && live == 1,
                    "warm reuse no job allocations");
        }
        int large_calls = 0;
        LargeCapture large;
        large.calls = &large_calls;
        large.payload.fill(std::byte{77});
        destination.add(large);
        require(!destination.error() && !destination.requests()[0]->invoke({}) && large_calls == 1,
                "large over-aligned callable");
        auto *large_pointer = destination.requests()[0].get();
        require(reinterpret_cast<std::uintptr_t>(large_pointer) % alignof(LargeCapture) == 0,
                "over-aligned job placement");
        destination.clear();
        allocation_probe::start(1);
        destination.add(large);
        allocation_probe::stop();
        require(!destination.error() && allocation_probe::calls == 0, "large aligned block reuse");
        destination.clear();
        auto owner = std::make_shared<int>(42);
        std::weak_ptr<int> weak = owner;
        destination.add([owner](MappedFileBytes) noexcept -> std::error_code {
            return *owner == 42 ? std::error_code{} : std::make_error_code(std::errc::io_error);
        });
        owner.reset();
        require(!weak.expired(), "callable capture retained");
        destination.clear();
        require(weak.expired(), "clear releases captured ownership");
    }
    require(allocation_probe::aligned_live == initial_blocks, "batch destruction frees all arena blocks");
    for (std::size_t failure : {1U, 2U}) {
        int live = 0, calls = 0;
        Capture capture(live, calls);
        ReadBatch batch;
        allocation_probe::start(failure);
        batch.add(capture);
        allocation_probe::stop();
        require(allocation_probe::failures == 1 && batch.error() == std::errc::not_enough_memory &&
                    batch.requests().empty() && live == 1,
                "cold arena/index failure cleanup");
        batch.add(capture);
        require(live == 1, "sticky error does not construct");
        require(run(-1, batch) == std::errc::not_enough_memory, "error precedes fd access");
        batch.clear();
        batch.add(capture);
        require(!batch.error() && live == 2, "failure clear/retry");
    }
    for (std::size_t failure : {1U, 2U}) {
        int live = 0, calls = 0;
        Capture capture(live, calls);
        ReadBatch batch;
        batch.reserve(1);
        batch.add(capture);
        allocation_probe::start(failure);
        batch.add(capture);
        allocation_probe::stop();
        require(allocation_probe::failures == 1 && batch.error() == std::errc::not_enough_memory &&
                    batch.requests().size() == 1 && live == 2,
                "growth failure preserves old job and destroys failed job");
        batch.clear();
        require(live == 1, "growth clear");
        batch.add(capture);
        batch.add(capture);
        require(!batch.error() && live == 3, "growth failure retry");
    }
    {
        int live = 0;
        Throws capture(live);
        ReadBatch batch;
        batch.add(capture);
        require(batch.error() == std::errc::io_error && live == 1 && batch.requests().empty(),
                "throwing constructor unwinds subobjects");
        capture.throw_copy = false;
        batch.clear();
        batch.add(capture);
        require(!batch.error() && live == 2, "throwing constructor retry");
        batch.reserve(SIZE_MAX);
        require(batch.error() == std::errc::value_too_large && batch.requests().size() == 1,
                "reserve failure retains jobs");
        ReadBatch moved(std::move(batch));
        require(moved.error() == std::errc::value_too_large && live == 2, "move preserves sticky error");
        moved.clear();
        require(live == 1, "errored move clear");
    }
    require(allocation_probe::aligned_live == initial_blocks, "failure batches free arena blocks");
    std::puts("PASS exact API, capture lifetime, move/reuse, large alignment, sticky and "
              "construction/allocation failures");
}
struct FD {
    int value;
    FD(const fs::path &p, int flags) : value(::open(p.c_str(), flags | O_CLOEXEC)) {
        require(value >= 0, "open fixture");
    }
    ~FD() { ::close(value); }
    operator int() const { return value; }
};
Buffer contents(int fd) {
    struct stat s{};
    require(!::fstat(fd, &s), "stat fixture");
    require(s.st_size >= 0, "nonnegative fixture size");
    Buffer b(static_cast<std::size_t>(s.st_size));
    require(::pread(fd, b.data(), b.size(), 0) == static_cast<ssize_t>(b.size()), "read fixture");
    return b;
}
std::byte *scratch(int fd) {
    auto file = FilePool::shared().acquire(fd, FileAccess::read);
    require(bool(file), "pool fixture");
    return file->owner->backup_scratch.get();
}
void buffers(const fs::path &dir) {
    auto p1 = dir / "source1", p2 = dir / "source2", b1 = dir / "backup1", b2 = dir / "backup2";
    auto one = fixture::pattern(600 * 1024 + 1, 0, 17), two = fixture::pattern(700 * 1024 + 7, 0, 123),
         prior = fixture::pattern(900 * 1024, 0, 88);
    fixture::write_file(p1, one);
    fixture::write_file(p2, two);
    fixture::write_file(b1, prior);
    fixture::write_file(b2, prior);
    FD f1(p1, O_RDWR), f2(p2, O_RDWR), d1(b1, O_RDWR), d2(b2, O_RDWR);
    source_one = f1;
    source_two = f2;
    std::byte payload{99};
    WriteBatch write_one;
    write_one.overwrite(0, {&payload, 1});
    require(!run(f1.value, write_one, d1.value) && contents(d1) == one, "initial backup snapshot");
    auto *buffer_one = scratch(f1);
    require(buffer_one, "buffer cached on original");
    require(!scratch(f2) && !scratch(d2), "second file pool admission without buffer");
    allocation_probe::start(1);
    WriteFailure failure;
    auto error = run(f2.value, write_one, d2.value, &failure);
    allocation_probe::stop();
    require(error == std::errc::not_enough_memory && allocation_probe::failures == 1 &&
                !failure.original_may_have_changed,
            "first buffer allocation failure returned before mutation");
    require(contents(f2) == two && contents(d2) == prior && !scratch(f2),
            "buffer failure preserves original and existing backup");
    require(!run(f2.value, write_one, d2.value) && contents(d2) == two, "buffer failure retry");
    auto *buffer_two = scratch(f2);
    require(buffer_two && buffer_one != buffer_two, "different originals own distinct buffers");
    one[0] = two[0] = payload;
    allocation_probe::start(1);
    error = run(f1.value, write_one, d1.value);
    allocation_probe::stop();
    require(!error && allocation_probe::calls == 0 && contents(d1) == one && scratch(f1) == buffer_one,
            "warm backup buffer no allocation and exact bytes");
    std::error_code e1, e2;
    arrived = 0;
    backup_barrier = true;
    std::thread t1([&] { e1 = run(f1.value, write_one, d1.value); }),
        t2([&] { e2 = run(f2.value, write_one, d2.value); });
    t1.join();
    t2.join();
    backup_barrier = false;
    require(!e1 && !e2 && contents(d1) == one && contents(d2) == two,
            "concurrent multi-chunk backup buffers isolated");
    one = fixture::pattern(WriteTuning::backup_copy_chunk_bytes + 3, 0, 37);
    require(!::ftruncate(f1, static_cast<off_t>(one.size())) &&
                ::pwrite(f1, one.data(), one.size(), 0) == static_cast<ssize_t>(one.size()),
            "reset shorter source");
    require(!run(f1.value, write_one, d1.value) && contents(d1) == one && scratch(f1) == buffer_one,
            "reused stale buffer tail does not leak past three-byte final chunk");
    one[0] = payload;
    auto source_before = contents(f2), backup_before = contents(d2);
    failed_source = f2;
    watched_backup = d2;
    watched_writes = 0;
    fail_source_read = true;
    error = run(f2.value, write_one, d2.value, &failure);
    fail_source_read = false;
    require(error == std::errc::io_error && !failure.original_may_have_changed && watched_writes == 0,
            "partial source read fails before backup pwrite");
    require(contents(f2) == source_before && contents(d2) == backup_before,
            "read failure preserves both files");
    require(!run(f2.value, write_one, d2.value) && contents(d2) == source_before,
            "partial read retry overwrites stale buffer bytes");
    std::array<std::size_t, 64> outputs{};
    ReadBatch reads;
    reads.reserve(outputs.size());
    for (auto &out : outputs)
        reads.add(
            [](MappedFileBytes bytes, std::size_t &result) noexcept -> std::error_code {
                result = bytes.size();
                return {};
            },
            out);
    require(!run(f1.value, reads, ReadHint::compute_heavy), "arena callbacks execute on workers");
    for (auto out : outputs)
        require(out == one.size(), "parallel callback outputs");
    std::puts("PASS cached backup allocation failure/retry, zero-allocation reuse, concurrent isolation, short "
              "tails/read failure and arena worker reads");
}
int run_fixture(int argc, char **argv) {
    jobs();
    fixture::TempDirectory dir(argc > 1 ? argv[1] : ".");
    buffers(dir.path);
    return 0;
}
