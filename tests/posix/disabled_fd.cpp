#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "fixture.hpp"
int main(int argc, char **argv) {
    std::string name = std::string(argc > 1 ? argv[1] : ".") + "/atomic-disabled.XXXXXX";
    char *path = name.data();
    const int fd = ::mkstemp(path);
    if (fd < 0)
        return 1;
    std::array<std::byte, 8> bytes{};
    const bool seeded = ::write(fd, bytes.data(), bytes.size()) == 8;
    const auto ec = atomic_overwrite(fd, bytes, 64);
    struct stat info{};
    const bool intact = ::fstat(fd, &info) == 0 && info.st_size == 8;
    ::close(fd);
    ::unlink(path);
    if (!seeded || !intact || ec != std::errc::operation_not_supported)
        return 2;
    std::puts("PASS fd disabled atomic capability rejects before mutation");
}
