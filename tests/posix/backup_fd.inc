#undef fstat
#undef pwrite
#undef fsync
#undef ftruncate
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include <unistd.h>
extern "C" ssize_t test_pwrite(int, const void *, size_t, off_t);
extern "C" int test_fsync(int);
extern "C" int test_ftruncate(int, off_t);
#include <sys/stat.h>
extern "C" int test_fstat(int, struct stat *);
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "fixture.hpp"
#include <iostream>
using fixture::Buffer;
using fixture::require;
namespace fs = std::filesystem;
namespace {
int mode = 0, writes = 0, source_flushes = 0, backup_probe = -1;
FileIdentity source_id{}, backup_id{};
std::string backup_name, moved_name;
bool held_through_flush = false, backup_flushed = false, ordering_checked = false;
Buffer ordering_before;
int source_probe = -1, directory_flushes = 0;
bool identity(int fd, FileIdentity id) {
    struct stat s{};
    return ::fstat(fd, &s) == 0 && FileIdentity{s.st_dev, s.st_ino} == id;
}
FileIdentity identify(int fd) {
    struct stat s{};
    require(!::fstat(fd, &s), "fstat");
    return {s.st_dev, s.st_ino};
}
struct FD {
    int value;
    FD(const fs::path &p, int flags) : value(::open(p.c_str(), flags | O_CLOEXEC)) {
        require(value >= 0, "open fixture");
    }
    ~FD() { ::close(value); }
    operator int() const { return value; }
};
Buffer reopen(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    require(bool(in), "reopen fixture");
    std::string s((std::istreambuf_iterator<char>(in)), {});
    Buffer b(s.size());
    std::memcpy(b.data(), s.data(), s.size());
    return b;
}
bool busy(std::error_code e) {
    return e == std::errc::resource_unavailable_try_again || e == std::errc::permission_denied;
}
} // namespace
extern "C" int test_fstat(int fd, struct stat *out) {
    int rc = ::fstat(fd, out);
    if (!rc && mode == 13 && backup_flushed && FileIdentity{out->st_dev, out->st_ino} == backup_id)
        ++out->st_ino;
    return rc;
}
extern "C" ssize_t test_pwrite(int fd, const void *p, size_t n, off_t at) {
    if (identity(fd, backup_id)) {
        if (mode == 1) {
            if (++writes == 1)
                return ::pwrite(fd, p, std::min<size_t>(n, 3), at);
            errno = ENOSPC;
            return -1;
        }
        if (mode == 5) {
            if (++writes == 1) {
                errno = EINTR;
                return -1;
            }
            return ::pwrite(fd, p, std::min<size_t>(n, 1001), at);
        }
    }
    return ::pwrite(fd, p, n, at);
}
extern "C" int test_ftruncate(int fd, off_t size) {
    if (mode == 6 && identity(fd, backup_id)) {
        errno = EIO;
        return -1;
    }
    if ((mode == 8 || mode == 9) && identity(fd, source_id)) {
        if (mode == 9 && ::ftruncate(fd, size))
            return -1;
        errno = EIO;
        return -1;
    }
    return ::ftruncate(fd, size);
}
extern "C" int test_fsync(int fd) {
    struct stat info{};
    if (::fstat(fd, &info))
        return -1;
    if (S_ISDIR(info.st_mode))
        ++directory_flushes;
    if (identity(fd, source_id)) {
        ++source_flushes;
        if (mode == 2 || (mode == 7 && source_flushes == 2)) {
            errno = EIO;
            return -1;
        }
        if (mode == 12 && source_flushes == 2) {
            auto ec = set_file_lock(backup_probe, F_WRLCK, false);
            held_through_flush = busy(ec);
            if (!ec)
                std::ignore = set_file_lock(backup_probe, F_UNLCK);
        }
    }
    if (identity(fd, backup_id)) {
        backup_flushed = true;
        if (mode == 3) {
            errno = EIO;
            return -1;
        }
        if (mode == 14) {
            if (::ftruncate(fd, 1))
                return -1;
        }
        if (mode == 15) {
            Buffer current(ordering_before.size()), copied(ordering_before.size());
            ordering_checked =
                ::pread(source_probe, current.data(), current.size(), 0) ==
                    static_cast<ssize_t>(current.size()) &&
                ::pread(backup_probe, copied.data(), copied.size(), 0) == static_cast<ssize_t>(copied.size()) &&
                current == ordering_before && copied == ordering_before;
        }
    }
    if (mode == 4 && S_ISDIR(info.st_mode)) {
        errno = EIO;
        return -1;
    }
    if (mode == 10 && identity(fd, backup_id)) {
        if (::rename(backup_name.c_str(), moved_name.c_str()))
            return -1;
        int other = ::open(backup_name.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (other < 0)
            return -1;
        auto n = ::write(other, "replacement", 11);
        ::close(other);
        if (n != 11)
            return -1;
    }
    return ::fsync(fd);
}
void basic(const fs::path &dir, const fs::path &backups) {
    auto p = (dir / "source").string(), b = (backups / "backup").string();
    auto before = fixture::pattern(8193, 0, 19);
    Buffer prior(17000, std::byte{9}), payload(7, std::byte{201});
    fixture::write_file(p, before);
    fixture::write_file(b, prior);
    FD src(p, O_RDWR), dst(b, O_WRONLY);
    require(::lseek(src, 3, SEEK_SET) == 3 && ::lseek(dst, 5, SEEK_SET) == 5, "set cursors");
    WriteBatch edits;
    edits.overwrite(17, payload);
    WriteFailure failure;
    require(!run(p, edits, dst.value, &failure), "path with fd backup");
    auto after = before;
    std::copy(payload.begin(), payload.end(), after.begin() + 17);
    require(reopen(p) == after && reopen(b) == before, "shorten old backup and publish");
    edits.clear();
    edits.insert(0, payload);
    edits.erase(100, 9);
    auto next = after;
    next.erase(next.begin() + 100, next.begin() + 109);
    next.insert(next.begin(), payload.begin(), payload.end());
    require(!run(src.value, edits, dst.value, &failure), "fd with fd backup");
    require(reopen(p) == next && reopen(b) == after, "mixed model and pre-edit copy");
    require(::lseek(src, 0, SEEK_CUR) == 3 && ::lseek(dst, 0, SEEK_CUR) == 5, "borrowed cursors unchanged");
    require(::fcntl(src, F_GETFD) >= 0 && ::fcntl(dst, F_GETFD) >= 0, "borrowed descriptors remain open");
    edits.clear();
    edits.overwrite(0, payload);
    FD same(p, O_WRONLY), ro(b, O_RDONLY), append(b, O_WRONLY | O_APPEND);
    require(run(src.value, edits, src.value) == std::errc::invalid_argument, "same fd");
    require(run(p, edits, same.value) == std::errc::invalid_argument, "same inode");
    require(run(src.value, edits, ro.value) == std::errc::bad_file_descriptor, "read-only backup");
    require(run(src.value, edits, append.value) == std::errc::invalid_argument, "append backup");
    require(run(p, edits, -1) == std::errc::bad_file_descriptor, "negative backup fd");
    FD folder(backups, O_RDONLY | O_DIRECTORY);
    require(run(p, edits, folder.value) == FileError::not_regular_file, "directory backup");
    require(reopen(p) == next && reopen(b) == after, "all admission failures leave both files unchanged");
    // Existing {} syntax must continue to select no backup, not integer fd zero.
    require(!run(p, edits, {}, &failure), "brace no-backup path call");
    require(!run(src.value, edits, {}, &failure), "brace no-backup fd call");
    require(reopen(b) == after, "no-backup leaves old backup untouched");
    WriteBatch bad;
    bad.reserve(SIZE_MAX);
    require(run(src.value, bad, dst.value, &failure) == std::errc::value_too_large &&
                failure.backup == BackupState::not_published,
            "batch errors precede backup work");
    auto marker = fs::path(p).parent_path() / "source.backup";
    fixture::write_file(marker, payload);
    require(run(p, edits, dst.value) == FileError::recovery_required, "path recovery marker");
    require(!run(src.value, edits, dst.value), "fd authority ignores marker");
    fs::remove(marker);
    // Descriptor identity is checked on every submission, including reused integer fds.
    auto alternate = (backups / "alternate").string();
    fixture::write_file(alternate, prior);
    FD second(alternate, O_WRONLY);
    require(::dup2(second, dst) >= 0, "reuse backup fd number");
    auto snapshot = reopen(p), previous_backup = reopen(b);
    require(!run(p, edits, dst.value) && reopen(alternate) == snapshot && reopen(b) == previous_backup,
            "reused fd targets new backup");
    auto moved = alternate + ".renamed";
    fs::rename(alternate, moved);
    require(!run(p, edits, dst.value) && reopen(moved) == reopen(p), "renamed backup descriptor");
    fs::remove(moved);
    struct stat unlinked{};
    const bool metadata = ::fstat(dst, &unlinked) == 0;
    require(metadata ? !run(p, edits, dst.value) : bool(run(p, edits, dst.value)),
            "unlinked backup follows descriptor where metadata permits");
}
void failures(const fs::path &dir, const fs::path &backups) {
    for (int test : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 13, 14, 15}) {
        auto p = (dir / ("fault-source-" + std::to_string(test))).string();
        auto b = (backups / ("fault-backup-" + std::to_string(test))).string();
        auto before = fixture::pattern(8193, 0, 71);
        Buffer prior(17000, std::byte{33}), payload(7, std::byte{98});
        fixture::write_file(p, before);
        fixture::write_file(b, prior);
        FD src(p, O_RDWR), dst(b, O_WRONLY), probe(b, O_RDWR);
        source_id = identify(src);
        backup_id = identify(dst);
        backup_probe = probe;
        source_probe = src;
        ordering_before = before;
        backup_name = b;
        moved_name = b + ".saved";
        writes = source_flushes = directory_flushes = 0;
        held_through_flush = backup_flushed = ordering_checked = false;
        WriteBatch edits;
        if (test == 8 || test == 9)
            edits.overwrite(before.size() + 10, payload);
        else
            edits.insert(3, payload);
        mode = test;
        WriteFailure failure;
        auto ec = run(src.value, edits, dst.value, &failure);
        mode = 0;
        auto actual = reopen(p);
        require(directory_flushes == 0, "fd-only transaction never flushes a directory");
        if (test == 4 || test == 5 || test == 10 || test == 12 || test == 15) {
            auto expected = before;
            expected.insert(expected.begin() + 3, payload.begin(), payload.end());
            require(!ec && actual == expected && reopen(test == 10 ? moved_name : b) == before,
                    "fd backup succeeds despite rename or irrelevant directory flush failure");
            if (test == 10) {
                Buffer replacement(11);
                std::memcpy(replacement.data(), "replacement", 11);
                require(reopen(b) == replacement, "replacement backup pathname untouched");
            }
            if (test == 12)
                require(held_through_flush, "backup locked through original fsync");
            if (test == 15)
                require(ordering_checked, "original intact and backup complete when backup flush begins");
        } else if (test == 7 || test == 9) {
            require(ec == FileError::partial_write && failure.original_may_have_changed &&
                        failure.backup == BackupState::durable,
                    "original failure preserves durable backup");
            require(reopen(b) == before, "backup intact after original failure");
        } else {
            require(bool(ec) && ec != FileError::partial_write && !failure.original_may_have_changed &&
                        actual == before,
                    "failure precedes original mutation");
            if (test == 1)
                require(failure.cause == std::errc::no_space_on_device && failure.operation_offset == 3,
                        "short-write diagnostics");
            if (test == 2)
                require(reopen(b) == prior, "source flush failure does not touch backup");
            if (test == 13 || test == 14)
                require(failure.cause == FileError::file_changed,
                        "post-flush backup identity/length changes reject before original mutation");
            if (test == 8)
                require(reopen(b) == before && failure.backup == BackupState::durable,
                        "resize failure leaves backup intact");
        }
        require(!set_file_lock(probe, F_WRLCK, false), "backup lock released after call");
        require(!set_file_lock(probe, F_UNLCK), "release test probe");
    }
}
void locking(const fs::path &dir, const fs::path &backups) {
    auto p = (dir / "lock-source").string(), b = (backups / "lock-backup").string();
    Buffer before(100, std::byte{3}), prior(200, std::byte{5}), payload(1, std::byte{7});
    fixture::write_file(p, before);
    fixture::write_file(b, prior);
    FD src(p, O_RDWR), dst(b, O_WRONLY), probe(b, O_RDWR);
    WriteBatch edits;
    edits.overwrite(0, payload);
    require(!set_file_lock(probe, F_WRLCK, false), "hold kernel backup lock");
    require(busy(run(src.value, edits, dst.value)), "busy OS backup fails without deadlock");
    require(!set_file_lock(probe, F_UNLCK), "release OS lock");
    {
        auto held = FilePool::shared().acquire(dst, FileAccess::write);
        require(bool(held), "hold borrowed backup lease");
        require(busy(run(src.value, edits, dst.value)), "busy borrowed backup fails without deadlock");
    }
    {
        auto held = FilePool::shared().acquire(fs::path(b), FileAccess::read_write);
        require(bool(held), "hold path backup lease");
        std::lock_guard lock(held->owner->writer_mutex);
        require(busy(run(src.value, edits, dst.value)), "busy writer mutex fails without deadlock");
    }
    require(reopen(p) == before && reopen(b) == prior, "busy cases preserve both files");
    require(!run(src.value, edits, dst.value) && reopen(b) == before, "retry after busy backup");
}
void sizes(const fs::path &dir, const fs::path &backups) {
    auto p = (dir / "size-source").string(), b = (backups / "size-backup").string();
    Buffer payload(3, std::byte{67});
    for (std::size_t size : {std::size_t{0}, std::size_t{1}, std::size_t{600 * 1024 + 7}}) {
        auto before = fixture::pattern(size, 0, 21);
        fixture::write_file(p, before);
        fixture::write_file(b, Buffer(size + 9, std::byte{9}));
        FD src(p, O_RDWR), dst(b, O_WRONLY);
        WriteBatch edits;
        edits.insert(0, payload);
        require(!run(src.value, edits, dst.value) && reopen(b) == before, "empty and multichunk snapshot");
        auto expected = before;
        expected.insert(expected.begin(), payload.begin(), payload.end());
        require(reopen(p) == expected, "size test original");
    }
}
int run_fixture(int argc, char **argv) {
    static_assert(noexcept(run(std::string_view{}, std::declval<const WriteBatch &>(), 0)));
    static_assert(noexcept(run(0, std::declval<const WriteBatch &>(), 0)));
    fixture::TempDirectory original(argc > 1 ? argv[1] : "."), backups(argc > 2 ? argv[2] : original.path);
    basic(original.path, backups.path);
    failures(original.path, backups.path);
    locking(original.path, backups.path);
    sizes(original.path, backups.path);
    std::puts(
        "PASS backup fd: path/fd originals, replacement, modes, aliases, ownership, empty/multichunk, injected "
        "copy/flush/truncate/identity failures, lock lifetime/contention, batch-error and {} compatibility");

    return 0;
}
