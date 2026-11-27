#include <unistd.h>
extern "C" int test_ftruncate(int, off_t);
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "probes.hpp"
#include "../atomic_support.hpp"
#include "fixture.hpp"
#include <iostream>
using fixture::Buffer;
using fixture::require;
namespace fs = std::filesystem;
int fail_shrink_fd = -1;
extern "C" int test_ftruncate(int fd, off_t size) {
    int result = ::ftruncate(fd, size);
    if (!result && fd == fail_shrink_fd) {
        errno = EIO;
        return -1;
    }
    return result;
}
struct FD {
    int fd;
    FD(const fs::path &p, int flags) : fd(::open(p.c_str(), flags | O_CLOEXEC)) { require(fd >= 0, "open"); }
    ~FD() { ::close(fd); }
    operator int() const { return fd; }
};
std::error_code size_callback(MappedFileBytes bytes, std::size_t &size) noexcept {
    size = bytes.size();
    return {};
}
std::int64_t timed_read(int fd, ReadBatch &batch) {
    auto start = std::chrono::steady_clock::now();
    require(!run(fd, batch), "timed read");
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start)
        .count();
}
std::error_code reference_fault(MappedFileBytes bytes, const std::shared_ptr<int> &owned, int &calls,
                                int fd) noexcept {
    ++calls;
    if (calls == 1 && ::ftruncate(fd, 1))
        return {errno, std::generic_category()};
    volatile auto byte = bytes.data()[bytes.size() - 1];
    (void)byte;
    return *owned == 5 ? std::error_code{} : std::make_error_code(std::errc::io_error);
}
Buffer contents(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    require(bool(in), "reopen");
    std::string s((std::istreambuf_iterator<char>(in)), {});
    Buffer b(s.size());
    std::memcpy(b.data(), s.data(), s.size());
    return b;
}
void recovery_reference(const fs::path &dir) {
    auto path = dir / "reference";
    fixture::write_file(path, Buffer(65536));
    FD fd(path, O_RDWR);
    auto owned = std::make_shared<int>(5);
    int calls = 0;
    ReadBatch batch;
    batch.add(reference_fault, owned, calls, fd.fd);
    require(owned.use_count() == 1, "batch borrows shared pointer reference");
    require(!run(fd.fd, batch) && calls == 2 && owned.use_count() == 1, "replay leaves ownership balanced");
    batch.clear();
    require(owned.use_count() == 1, "clear retains no ownership leak");
}
void resize_cache(const fs::path &dir) {
    auto path = (dir / "resize").string(), backup = (dir / "snapshot").string();
    fixture::write_file(path, Buffer(65536));
    fixture::write_file(backup, Buffer(131072));
    FD fd(path, O_RDWR), b(backup, O_RDWR);
    std::size_t size = 0;
    ReadBatch reads;
    reads.add(size_callback, size);
    require(!run(fd.fd, reads) && size == 65536 && bool(testing::has_cached_view(fd)), "warm original mapping");
    WriteBatch edits;
    edits.erase(32768, 32768);
    require(!run(fd.fd, edits), "own shrink");
    require(!testing::has_cached_view(fd), "own successful resize invalidates read cache");
    auto us = timed_read(fd, reads);
    require(size == 32768, "new original size");
    std::cout << "own_shrink_next_read_us=" << us << '\n';
    // The path overload performs the same successful-resize cache maintenance.
    edits.clear();
    edits.erase(16384, 16384);
    require(!run(path, edits) && !testing::has_cached_view(fd), "path own shrink invalidates cache");
    require(!run(fd.fd, reads) && size == 16384, "path resized view");
    require(!run(b.fd, reads) && bool(testing::has_cached_view(b)), "warm backup mapping");
    std::byte byte{1};
    edits.clear();
    edits.overwrite(0, {&byte, 1});
    require(!run(fd.fd, edits, b.fd) && !testing::has_cached_view(b),
            "successful backup shrink invalidates cache");
    us = timed_read(b, reads);
    require(size == 16384, "new backup size");
    std::cout << "backup_shrink_next_read_us=" << us << '\n';
    // Unknown external changes retain settling and recovery.
    require(::ftruncate(fd, 8192) == 0 && bool(testing::has_cached_view(fd)),
            "external shrink retains cached evidence");
    us = timed_read(fd, reads);
    require(
        size == 8192 &&
            us >= std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::milliseconds(200)).count(),
        "external shrink still settles");
    std::cout << "external_shrink_settle_us=" << us << '\n';
    edits.clear();
    edits.erase(4096, 4096);
    fail_shrink_fd = fd;
    require(run(fd.fd, edits) == FileError::partial_write, "uncertain own failure classification");
    fail_shrink_fd = -1;
    require(bool(testing::has_cached_view(fd)), "uncertain resize retains cached evidence");
    us = timed_read(fd, reads);
    require(
        size == 4096 &&
            us >= std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::milliseconds(200)).count(),
        "uncertain resize still settles");
    std::cout << "failed_shrink_settle_us=" << us << '\n';
    if (!fixture::expect_atomics) return;
    require(!atomic_overwrite(fd.fd, {&byte, 1}, 8192) && !testing::has_cached_view(fd),
            "atomic fd growth invalidates cache");
    require(!run(fd.fd, reads) && size == 8196, "atomic fd grown view");
}
void atomic_admission(const fs::path &dir) {
    auto path = dir / "atomic-fd", other = dir / "other-fd";
    Buffer before(32, std::byte{2}), payload(2, std::byte{9});
    fixture::write_file(path, before);
    fixture::write_file(other, Buffer(32, std::byte{3}));
    FD rw(path, O_RDWR), ro(path, O_RDONLY), wo(path, O_WRONLY), append(path, O_RDWR | O_APPEND);
    require(atomic_overwrite(ro.fd, payload, 0) == std::errc::bad_file_descriptor, "readonly atomic fd");
    require(atomic_overwrite(wo.fd, payload, 0) == std::errc::bad_file_descriptor,
            "write-only mapped atomic fd");
    require(atomic_overwrite(append.fd, payload, 0) == std::errc::invalid_argument, "append atomic fd");
    require(atomic_overwrite({}, payload, 0) == std::errc::invalid_argument, "empty path remains rejected");
    require(atomic_overwrite(-1, payload, 0) == std::errc::bad_file_descriptor, "negative atomic fd");
    int closed = ::dup(rw);
    require(closed >= 0 && !::close(closed), "close duplicate");
    require(atomic_overwrite(closed, payload, 0) == std::errc::bad_file_descriptor, "closed atomic fd");
    FD directory(dir, O_RDONLY | O_DIRECTORY);
    require(atomic_overwrite(directory.fd, payload, 0) == FileError::not_regular_file, "directory atomic fd");
    require(contents(path) == before, "rejections do not mutate");
    auto marker = dir / "atomic-fd.backup";
    fixture::write_file(marker, payload);
    require(atomic_overwrite(path.string(), payload, 0) == FileError::recovery_required &&
                contents(path) == before,
            "atomic path honors recovery marker");
    require(!atomic_overwrite(rw.fd, payload, 0), "atomic fd authority ignores marker");
    before[0] = before[1] = payload[0];
    fs::remove(marker);
    ReadBatch batch;
    batch.add(
        [](MappedFileBytes, int fd) noexcept -> std::error_code {
            std::byte b{4};
            return atomic_overwrite(fd, {&b, 1}, 0);
        },
        rw.fd);
    require(run(rw.fd, batch) == std::errc::operation_in_progress && contents(path) == before,
            "nested atomic fd rejected");
    require(::lseek(rw, 7, SEEK_SET) == 7 && !atomic_overwrite(rw.fd, payload, 2) &&
                ::lseek(rw, 0, SEEK_CUR) == 7,
            "fd cursor preserved");
    auto moved = dir / "atomic-moved";
    fs::rename(path, moved);
    require(!atomic_overwrite(rw.fd, payload, 4), "atomic fd follows verified rename");
    FD second(other, O_RDWR);
    require(::dup2(second, rw) >= 0, "reuse fd integer");
    require(!atomic_overwrite(rw.fd, payload, 6), "reused fd revalidates identity");
    auto expected = Buffer(32, std::byte{3});
    expected[6] = expected[7] = payload[0];
    require(contents(other) == expected, "new fd inode updated");
    fs::remove(other);
    struct stat unlinked{};
    bool metadata = ::fstat(rw.fd, &unlinked) == 0;
    auto result = atomic_overwrite(rw.fd, payload, 0);
    require(metadata ? !result : bool(result), "atomic follows unlinked fd where metadata permits");
}
int main(int argc, char **argv) {
    fixture::TempDirectory dir(argc > 1 ? argv[1] : ".");
    recovery_reference(dir.path);
    resize_cache(dir.path);
    if (fixture::expect_atomics) atomic_admission(dir.path);
    std::cout << "PASS reference-safe recovery, successful/uncertain/external resize caches, atomic fd "
                 "admission/ownership/identity\n";

    return 0;
}
