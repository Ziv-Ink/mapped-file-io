#include "fixture.hpp"
#include <sys/resource.h>
#include <sys/wait.h>

static void die_outside_checkpoint(bool paging_fault) {
    const rlimit limit{0, 0};
    setrlimit(RLIMIT_CORE, &limit);
    const auto page = sysconf(_SC_PAGESIZE);
    fixture::require(page > 0, "query page size");
    int fd = open("second.bin", O_CREAT | O_TRUNC | O_RDWR, 0600);
    fixture::require(fd >= 0 && ftruncate(fd, page) == 0, "prepare second file");
    auto other = mmap(nullptr, static_cast<std::size_t>(page), PROT_READ, MAP_SHARED, fd, 0);
    fixture::require(other != MAP_FAILED && ftruncate(fd, 0) == 0, "invalidate second mapping");
    mapped_file_io::ReadBatch batch;
    batch.add([=](mapped_file_io::MappedFileBytes) noexcept -> std::error_code {
        if (paging_fault) {
            const auto byte = *static_cast<const volatile std::byte *>(other);
            (void)byte;
        } else {
            raise(SIGBUS);
        }
        return {};
    });
    (void)mapped_file_io::run("source.bin", batch);
    _exit(3);
}

int main() {
    fixture::write_file("source.bin", {std::byte{1}});
    for (bool paging_fault : {false, true}) {
        const auto child = fork();
        fixture::require(child >= 0, "fork");
        if (child == 0)
            die_outside_checkpoint(paging_fault);
        int status{};
        fixture::require(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
                             WTERMSIG(status) == SIGBUS,
                         "unrelated SIGBUS retains fatal disposition");
    }
}
