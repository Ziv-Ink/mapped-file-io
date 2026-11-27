#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "fixture.hpp"
#include <fstream>
#ifdef __linux__
#include <sys/vfs.h>
#endif
using fixture::Buffer;
using fixture::require;
namespace fs = std::filesystem;
Buffer contents(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(f)), {});
    Buffer b(s.size());
    std::memcpy(b.data(), s.data(), s.size());
    return b;
}
int main(int argc, char **argv) {
    fixture::TempDirectory tmp(argc > 1 ? argv[1] : "."), backups(argc > 2 ? argv[2] : ".");
    auto path = tmp.path / "original";
    Buffer before(64, std::byte{17}), payload(2, std::byte{99});
    fixture::write_file(path, before);
    int fd = ::open(path.c_str(), O_RDWR);
    require(fd >= 0, "open original");
    bool fuse = false;
#ifdef __linux__
    struct statfs storage{};
    fuse = ::fstatfs(fd, &storage) == 0 && storage.f_type == 0x65735546;
#endif
    WriteBatch edits;
    edits.overwrite(4, payload);
    auto absolute = backups.path / "absolute-copy";
    require(!run(fd, edits, absolute.string()) && contents(absolute) == before,
            "fd original with absolute path snapshot");
    auto after = before;
    after[4] = after[5] = payload[0];
    require(contents(path) == after, "fd original modified");
    auto check_relative = [&](const char *name, const fs::path &source) {
        auto result = run(fd, edits, name);
        if (fuse && result) {
            std::printf("FUSE relative pathname snapshot rejected code=%d message=%s\n", result.value(),
                        result.message().c_str());
            require((result == std::errc::operation_not_supported || result == std::errc::permission_denied ||
                     result == std::errc::operation_not_permitted) &&
                        !fs::exists(tmp.path / name) && contents(source) == after,
                    "unsupported publication rejects before source mutation");
        } else
            require(!result && contents(tmp.path / name) == after,
                    "relative snapshot uses descriptor path hint");
    };
    check_relative("relative-copy", path);
    auto moved = tmp.path / "moved";
    fs::rename(path, moved);
    fixture::write_file(path, before);
    check_relative("renamed-copy", moved);
    require(contents(path) == before, "replacement name never modified by fd");
    if (!fuse) {
        fs::remove(moved);
        auto detached = backups.path / "detached-copy";
        require(!run(fd, edits, detached.string()) && contents(detached) == after,
                "unlinked fd can publish absolute path snapshot");
    }
    require(::fcntl(fd, F_GETFD) >= 0, "caller descriptor remains open");
    ::close(fd);
    std::puts("PASS fd absolute/relative path backup semantics and pathname replacement; FUSE retains "
              "publication restrictions");
}
