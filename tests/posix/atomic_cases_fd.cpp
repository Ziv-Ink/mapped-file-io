#include <unistd.h>
extern "C" int test_fsync(int);
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "probes.hpp"
#include "fixture.hpp"
#include <iostream>
namespace {
int fault_mode = 0, probe_fd = -1;
bool fail_flush = false;
void mapped_test_before_access() noexcept {
    if (fault_mode == 3)
        (void)::ftruncate(probe_fd, 0);
    if (fault_mode == 4)
        (void)::ftruncate(probe_fd, 1);
}
void mapped_test_after_fault() noexcept {}
} // namespace
extern "C" int test_fsync(int fd) {
    if (fail_flush) {
        errno = EIO;
        return -1;
    }
    return ::fsync(fd);
}
int mapped_file_io::testing::atomic_checkpoint(std::size_t, bool stored) noexcept {
    return ((!stored && fault_mode == 1) || (stored && fault_mode == 2)) ? EIO : 0;
}

namespace {
using fixture::Buffer;
using fixture::require;
Buffer read_file(const std::string &p) {
    std::ifstream file(p, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(file)), {});
    Buffer out(bytes.size());
    std::memcpy(out.data(), bytes.data(), bytes.size());
    return out;
}
std::error_code submit_atomic(const std::string &p, MappedFileBytes bytes, std::int64_t at) {
    int fd = ::open(p.c_str(), O_RDWR);
    require(fd >= 0, "open atomic fd");
    require(::lseek(fd, 3, SEEK_SET) == 3, "set fd position");
    auto ec = atomic_overwrite(fd, bytes, at);
    require(::lseek(fd, 0, SEEK_CUR) == 3, "atomic preserves borrowed position");
    require(::close(fd) == 0, "caller closes atomic fd");
    return ec;
}
[[maybe_unused]] std::error_code diagnosed(const std::string &p, MappedFileBytes bytes, std::int64_t at,
                                           WriteFailure &f) {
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
    fixture::TempDirectory temp(argc > 1 ? argv[1] : ".");
    const auto path = (temp.path / "atomic").string();
    const Buffer marker(8, std::byte{0x73});
    if (!testing::atomics_available())
        return 77;
    unsigned cases = 0;
    const auto page = static_cast<unsigned>(::sysconf(_SC_PAGESIZE));
    for (bool page_edges : {false, true}) {
        for (unsigned initial : (page_edges ? std::array{page - 1, page, page + 1, 2 * page - 1, 2 * page + 8}
                                            : std::array{0U, 1U, 7U, 8U, 15U}))
            for (unsigned at = page_edges ? page - 9 : 0; at < (page_edges ? page + 11 : 16); ++at)
                for (unsigned n = 1; n <= 8; ++n) {
                    const auto before = fixture::pattern(initial, 0, 7);
                    fixture::write_file(path, before);
                    const auto ec = submit_atomic(path, std::span(marker).first(n), at);
                    const auto width = n <= 4 - at % 4 ? 4U : (n <= 8 - at % 8 ? 8U : 0U);
                    auto expected = before;
                    if (!width)
                        require(ec == std::errc::invalid_argument, "invalid word geometry rejected");
                    else {
                        require(!ec, "atomic overwrite succeeds");
                        expected.resize(std::max<std::size_t>(initial, at - at % width + width));
                        std::copy_n(marker.begin(), n, expected.begin() + at);
                    }
                    require(read_file(path) == expected, "atomic payload, neighbors, holes, padded EOF");
                    ++cases;
                }
    }
    fixture::write_file(path, marker);
    require(submit_atomic(path, {}, 0) == std::error_code{}, "empty atomic no-op");
    require(submit_atomic(path, marker, -1) == std::errc::invalid_argument, "negative atomic offset");
    require(submit_atomic(path, marker, INT64_MAX - 3) == std::errc::value_too_large, "offset overflow");
    {
        sigset_t bus{}, saved{};
        sigemptyset(&bus);
        sigaddset(&bus, SIGBUS);
        require(!pthread_sigmask(SIG_BLOCK, &bus, &saved), "block SIGBUS");
        require(submit_atomic(path, marker, 128) == std::errc::operation_not_permitted &&
                    read_file(path) == marker,
                "blocked signal rejects before growth");
        require(!pthread_sigmask(SIG_SETMASK, &saved, nullptr), "restore SIGBUS mask");
        const Buffer before(16, std::byte{0x11});
        for (int mode : {1, 2, 3, 4, 5}) {
            fixture::write_file(path, before);
            probe_fd = ::open(path.c_str(), O_RDWR);
            require(probe_fd >= 0, "open truncate descriptor");
            fault_mode = mode;
            fail_flush = mode == 5;
            WriteFailure f;
            auto ec = diagnosed(path, std::span(marker).first(2), 6, f);
            fault_mode = 0;
            fail_flush = false;
            ::close(probe_fd);
            const auto actual = read_file(path);
            if (mode == 1)
                require(ec == std::errc::io_error && !f.original_may_have_changed && actual == before,
                        "pre-store failure leaves original intact");
            else {
                require(ec == FileError::partial_write && f.original_may_have_changed,
                        "post-mutation classification");
                if (mode == 3)
                    require(f.cause == FileError::file_changed && actual.empty(), "SIGBUS recovered");
                else if (mode == 4)
                    require(f.cause == FileError::file_changed && actual == Buffer(1, before[0]),
                            "same-page shrink caught");
                else {
                    auto expected = before;
                    expected[6] = expected[7] = marker[0];
                    require(f.cause == std::errc::io_error && actual == expected,
                            "post-store failure retains full payload");
                }
            }
        }
        fixture::write_file(path, before);
        struct sigaction prior{}, other{};
        other.sa_handler = SIG_IGN;
        sigemptyset(&other.sa_mask);
        require(!::sigaction(SIGBUS, &other, &prior), "replace handler");
        require(submit_atomic(path, marker, 64) == std::errc::operation_not_supported &&
                    read_file(path) == before,
                "handler replacement rejected before growth");
        require(!::sigaction(SIGBUS, &prior, nullptr), "restore handler");
    }
    std::cout << "PASS fd " << cases << " atomic geometry/EOF cases; supported=" << testing::atomics_available()
              << "; failure checks\n";

    return 0;
}

namespace mapped_file_io::testing {
void before_access() noexcept { ::mapped_test_before_access(); }
void after_fault() noexcept { ::mapped_test_after_fault(); }
} // namespace mapped_file_io::testing
