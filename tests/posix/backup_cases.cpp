#include <unistd.h>
extern "C" ssize_t test_pwrite(int, const void *, size_t, off_t);
extern "C" int test_fsync(int);
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "probes.hpp"
#include "fixture.hpp"
namespace {
int mode = 0, write_calls = 0;
struct FileIdentity {
    dev_t device;
    ino_t inode;
    bool operator==(const FileIdentity &) const = default;
};
FileIdentity original_id{};
bool original(int fd) {
    struct stat s{};
    return ::fstat(fd, &s) == 0 && original_id == FileIdentity{s.st_dev, s.st_ino};
}
} // namespace
extern "C" ssize_t test_pwrite(int fd, const void *p, size_t n, off_t at) {
    if (mode == 1) {
        if (++write_calls == 1)
            return ::pwrite(fd, p, std::min<size_t>(n, 3), at);
        errno = ENOSPC;
        return -1;
    }
    if (mode == 5 && ++write_calls == 1) {
        errno = EINTR;
        return -1;
    }
    return ::pwrite(fd, p, n, at);
}
extern "C" int test_fsync(int fd) {
    struct stat s{};
    ::fstat(fd, &s);
    if ((mode == 2 && original(fd)) || (mode == 3 && !original(fd) && S_ISREG(s.st_mode)) ||
        (mode == 4 && S_ISDIR(s.st_mode))) {
        errno = EIO;
        return -1;
    }
    return ::fsync(fd);
}
namespace {
using fixture::Buffer;
using fixture::require;
Buffer read_file(const std::filesystem::path &p) {
    std::ifstream f(p, std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(f)), {});
    Buffer b(s.size());
    std::memcpy(b.data(), s.data(), s.size());
    return b;
}
} // namespace
int main(int argc, char **argv) {
    fixture::TempDirectory temp(argc > 1 ? argv[1] : ".");
    fixture::TempDirectory backups(argc > 2 ? argv[2] : temp.path);
    const auto path = (temp.path / "original.bin").string();
    const auto before = fixture::pattern(8193, 0, 71);
    const Buffer replacement(7, std::byte{0x62});
    for (int test = 1; test <= 5; ++test) {
        fixture::write_file(path, before);
        const auto snapshot = (backups.path / std::to_string(test)).string();
        struct stat s{};
        require(!::stat(path.c_str(), &s), "stat original");
        original_id = {s.st_dev, s.st_ino};
        WriteBatch writes;
        writes.insert(3, replacement);
        WriteFailure failure;
        write_calls = 0;
        mode = test;
        const auto ec = run(path, writes, snapshot, &failure);
        mode = 0;
        if (test == 5) {
            auto expected = before;
            expected.insert(expected.begin() + 3, replacement.begin(), replacement.end());
            require(!ec && read_file(path) == expected && read_file(snapshot) == before,
                    "interrupted backup write retried");
        } else {
            require(ec && ec != FileError::partial_write && !failure.original_may_have_changed &&
                        read_file(path) == before,
                    "backup failure leaves original wholly intact");
            if (test == 4)
                require(read_file(snapshot) == before && failure.backup == BackupState::published_unconfirmed,
                        "directory flush failure preserves complete published snapshot");
            else
                require(!std::filesystem::exists(snapshot), "unpublished backup not exposed");
        }
        require(writes.requests().size() == 1, "submission retains batch");
    }
    fixture::write_file(path, before);
    const auto marker = (temp.path / "original.backup.bin").string();
    fixture::write_file(marker, replacement);
    WriteBatch writes;
    writes.overwrite(0, replacement);
    WriteFailure failure;
    require(run(path, writes, {}, &failure) == FileError::recovery_required && read_file(path) == before,
            "recovery marker blocks mutation");
    std::puts(
        "PASS backup short-write/ENOSPC, source/staging/directory flush failures, EINTR, recovery marker");

    return 0;
}
