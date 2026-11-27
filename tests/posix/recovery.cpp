#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "fixture.hpp"
#include <sys/wait.h>
#include <sys/resource.h>
#ifdef __APPLE__
#include <mach/vm_page_size.h>
#endif
using fixture::require;
void check(const std::filesystem::path &dir, bool parallel, bool repeat, bool by_fd) {
    const auto path = (dir / "replay").string();
#ifdef __APPLE__
    const auto page = static_cast<std::size_t>(vm_kernel_page_size);
#else
    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
#endif
    fixture::write_file(path, fixture::Buffer(32 * page, std::byte{'R'}));
    const int fd = ::open(path.c_str(), O_RDWR);
    require(fd >= 0, "open truncate fd");
    unsigned attempts = 0, completed = 0;
    const auto submitter = std::this_thread::get_id();
    bool faulted_on_worker = false;
    const auto callback = [&](MappedFileBytes bytes) noexcept -> std::error_code {
        faulted_on_worker = std::this_thread::get_id() != submitter;
        ++attempts;
        if (repeat || attempts == 1) {
            if (bytes.size() < 2 * page || ::ftruncate(fd, static_cast<off_t>(bytes.size() - page)))
                return std::make_error_code(std::errc::io_error);
        }
        const volatile std::byte *tail = &bytes.back();
        const auto byte = *tail;
        ++completed;
        return bytes.size() == 31 * page && byte == std::byte{'R'} ? std::error_code{}
                                                                   : FileError::file_changed;
    };
    ReadBatch batch;
    if (parallel)
        for (unsigned n = 1; n < 16; ++n)
            batch.add([](MappedFileBytes) noexcept -> std::error_code { return {}; });
    batch.add(callback);
    const auto start = std::chrono::steady_clock::now();
    const auto ec = by_fd ? run(fd, batch) : run(path, batch);
    require(faulted_on_worker == parallel, "fault ran on the expected thread");
    if (repeat)
        require(ec == FileError::mapping_recovery_timed_out && attempts >= 2 && !completed &&
                    std::chrono::steady_clock::now() - start >= std::chrono::seconds(1),
                "bounded repeated-fault timeout");
    else
        require(!ec && attempts == 2 && completed == 1, "successful mapped replay");
    require(batch.requests().size() == (parallel ? 16U : 1U), "batch preserved after submission");
    batch.clear();
    const auto length = std::filesystem::file_size(path);
    batch.add([length](MappedFileBytes b) noexcept -> std::error_code {
        return b.size() == length && b.back() == std::byte{'R'} ? std::error_code{} : FileError::file_changed;
    });
    require(!(by_fd ? run(fd, batch) : run(path, batch)), "new submission uses refreshed view");
    ::close(fd);
}
int main(int argc, char **argv) {
    fixture::TempDirectory temp(argc > 1 ? argv[1] : ".");
    for (bool by_fd : {false, true})
        for (bool parallel : {false, true})
            for (bool repeat : {false, true}) {
                const auto pid = ::fork();
                require(pid >= 0, "fork recovery child");
                if (!pid) {
                    const rlimit limit{0, 0};
                    ::setrlimit(RLIMIT_CORE, &limit);
                    check(temp.path, parallel, repeat, by_fd);
                    ::_exit(0);
                }
                int status{};
                require(::waitpid(pid, &status, 0) == pid, "wait recovery child");
                require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                        "recovery child passes without fatal signal");
            }
    std::puts("PASS four mapped-read recovery cases: serial/worker replay and serial/worker timeout");
}
