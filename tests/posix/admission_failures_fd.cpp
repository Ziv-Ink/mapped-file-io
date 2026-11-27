#include <sys/mman.h>
#include <unistd.h>
extern "C" void *test_mmap(void *, size_t, int, int, int, off_t);
extern "C" int test_ftruncate(int, off_t);
extern "C" int test_munmap(void *, size_t);
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "probes.hpp"
#include "fixture.hpp"
#ifdef __linux__
#include <sys/vfs.h>
#endif
namespace {
int mode = 0, probe = -1;
const char *original_path = nullptr, *replacement_path = nullptr;
} // namespace
extern "C" void *test_mmap(void *p, size_t n, int prot, int flags, int fd, off_t offset) {
    if (mode == 1 && (flags & MAP_SHARED) && (prot & PROT_WRITE)) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return ::mmap(p, n, prot, flags, fd, offset);
}
extern "C" int test_ftruncate(int fd, off_t size) {
    if (mode == 2) {
        errno = ENOSPC;
        return -1;
    }
    if (mode == 3) {
        if (::ftruncate(fd, size))
            return -1;
        errno = EIO;
        return -1;
    }
    return ::ftruncate(fd, size);
}
extern "C" int test_munmap(void *p, size_t n) {
    if (mode == 4) {
        mode = 0;
        errno = EIO;
        return -1;
    }
    return ::munmap(p, n);
}
int mapped_file_io::testing::atomic_checkpoint(std::size_t, bool stored) noexcept {
    if (mode == 5 && !stored)
        return ::rename(replacement_path, original_path) == 0 ? 0 : EIO;
    if (mode == 6 && stored)
        return ::ftruncate(probe, 1) == 0 ? 0 : EIO;
    return 0;
}

namespace {
using fixture::Buffer;
using fixture::require;
Buffer read_file(const std::string &p) {
    std::ifstream f(p, std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(f)), {});
    Buffer b(s.size());
    std::memcpy(b.data(), s.data(), s.size());
    return b;
}
std::error_code diagnosed(const std::string &p, MappedFileBytes bytes, std::int64_t at, WriteFailure &f) {
    f = {};
    int fd = ::open(p.c_str(), O_RDWR);
    require(fd >= 0, "open atomic fd");
    f.cause = testing::atomic_cause(fd, bytes, at, f);
    require(::fcntl(fd, F_GETFD) >= 0, "atomic borrows fd");
    ::close(fd);
    return f.cause && f.original_may_have_changed ? make_error_code(FileError::partial_write) : f.cause;
}
} // namespace
int main(int argc, char **argv) {
    if (!testing::atomics_available())
        return 77;
    fixture::TempDirectory temp(argc > 1 ? argv[1] : ".");
    const auto path = (temp.path / "original").string();
    const auto next = (temp.path / "replacement").string();
    const Buffer before(16, std::byte{0x11}), payload(2, std::byte{0x73}), other(31, std::byte{0x44});
    for (int test = 1; test <= 6; ++test) {
        fixture::write_file(path, before);
        fixture::write_file(next, other);
        probe = ::open(path.c_str(), O_RDWR);
        require(probe >= 0, "open independent descriptor");
        original_path = path.c_str();
        replacement_path = next.c_str();
        mode = test;
        WriteFailure f;
        auto ec = diagnosed(path, payload, test <= 3 ? 64 : 6, f);
        mode = 0;
        const auto actual = read_file(path);
        if (test <= 2)
            require(ec == (test == 1 ? std::errc::not_enough_memory : std::errc::no_space_on_device) &&
                        !f.original_may_have_changed && actual == before,
                    "mapping/resize rejection precedes mutation");
        else if (test == 5) {
            require(actual == other, "fd never touches the replacement pathname inode");
            struct stat status{};
            int observed = ::fstat(probe, &status);
            int observed_errno = errno;
            std::printf(
                "replacement fd metadata=%d errno=%d size=%lld result=%d cause=%d stage=%d changed=%d\n",
                observed, observed ? observed_errno : 0, static_cast<long long>(status.st_size), ec.value(),
                f.cause.value(), static_cast<int>(f.stage), f.original_may_have_changed);
            bool fuse = false;
#ifdef __linux__
            struct statfs filesystem{};
            fuse = ::fstatfs(probe, &filesystem) == 0 && filesystem.f_type == 0x65735546;
#endif
            if (fuse && ec) {
                require(ec == FileError::partial_write && f.original_may_have_changed &&
                            f.cause == FileError::file_changed && f.stage == WriteStage::finalization,
                        "FUSE unlinked inode inconsistency is reported after mutation");
            } else if (observed == 0) {
                require(!ec, "fd follows open object after pathname replacement");
                Buffer old(before.size());
                require(::pread(probe, old.data(), old.size(), 0) == static_cast<ssize_t>(old.size()),
                        "read old inode");
                auto expected = before;
                expected[6] = expected[7] = payload[0];
                require(old == expected, "fd updated original open inode");
            } else
                require(ec == FileError::partial_write && f.original_may_have_changed &&
                            f.cause == std::error_code(observed_errno, std::generic_category()),
                        "filesystem metadata failure after publication remains partial_write");
        } else {
            require(ec == FileError::partial_write && f.original_may_have_changed,
                    "mutated original gets partial_write");
            if (test == 3) {
                auto expected = before;
                expected.resize(68);
                require(actual == expected && f.cause == std::errc::io_error,
                        "resize failure tracks observed growth");
            } else if (test == 4) {
                auto expected = before;
                expected[6] = expected[7] = payload[0];
                require(actual == expected && f.cleanup_error == std::errc::io_error,
                        "unmap failure preserves full payload and cleanup error");
            } else
                require(actual == Buffer(1, before[0]) && f.cause == FileError::file_changed,
                        "post-store shrink detected");
        }
        require(::close(probe) == 0, "close independent descriptor");
    }
    std::puts("PASS fd atomic mmap/resize/unmap failures, observed partial growth, path replacement, "
              "post-store truncation");

    return 0;
}
