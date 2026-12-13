#define _POSIX_C_SOURCE 200809L
#include "../mapped_file_io.h"
#include <fcntl.h>
#include <omp.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); abort(); } } while (0)
enum { workers = 4 };
static size_t page;

typedef struct {
    atomic_uint entered;
    atomic_bool truncated;
} gate;

static void rendezvous(gate *g)
{
    // Every worker reaches this gate before a fault or retry is possible.
    atomic_fetch_add(&g->entered, 1);
    while (atomic_load(&g->entered) != workers) sched_yield();
}

static int fixture(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && ftruncate(fd, (off_t)(2 * page)) == 0);
    CHECK(pwrite(fd, "H", 1, 0) == 1);
    return fd;
}

static void read_after_truncate(const char *path, int fd, gate *g, int worker, bool selective)
{
    volatile unsigned attempts = 0;
    mapped_file_status status = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 1, status) {
        if (++attempts == 1) {
            CHECK(size == 2 * page);
            rendezvous(g);
            if (worker == 0) {
                CHECK(ftruncate(fd, (off_t)page) == 0);
                atomic_store(&g->truncated, true);
            }
            while (!atomic_load(&g->truncated)) sched_yield();
            if (!selective || worker < 2) {
                (void)((const volatile uint8_t *)data)[page];
                abort();
            }
            CHECK(data[0] == 'H');
        } else {
            CHECK(attempts == 2 && size == page && data[0] == 'H');
        }
    } ON_ERROR {}
    if (selective && worker >= 2) CHECK(status == MAPPED_FILE_CHANGED && attempts == 1);
    else CHECK(status == MAPPED_FILE_OK && attempts == 2);
}

static void concurrent_reads(bool selective)
{
    const char *path = selective ? "selective-read" : "all-read";
    int fd = fixture(path);
    gate g = {};
#pragma omp parallel for num_threads(workers) schedule(static, 1)
    for (int worker = 0; worker < workers; ++worker) {
        CHECK(omp_get_num_threads() == workers && omp_get_thread_num() == worker);
        read_after_truncate(path, fd, &g, worker, selective);
    }
    CHECK(close(fd) == 0 && unlink(path) == 0);
    puts(selective ? "PASS two faulting readers retried and two head-only readers reported CHANGED"
                   : "PASS four overlapping OpenMP readers recovered and retried");
}

static void write_after_truncate(const char *path, int fd, gate *g, int worker, bool dirty)
{
    volatile unsigned attempts = 0;
    const uint8_t value = (uint8_t)('A' + worker);
    mapped_file_status status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 1, status) {
        if (++attempts == 1) {
            if (worker != 1 || dirty)
                CHECK(mapped_file_overwrite(0, &value, 1) == MAPPED_FILE_OK);
            rendezvous(g);
            if (worker == 1) {
                CHECK(ftruncate(fd, (off_t)page) == 0);
                if (dirty) (void)mapped_file_overwrite(page, &value, 1);
                else (void)mapped_file_insert(0, file_bytes + page, 1);
                abort();
            }
        } else {
            CHECK(worker == 1 && !dirty && attempts == 2);
            CHECK(mapped_file_overwrite(0, &value, 1) == MAPPED_FILE_OK);
        }
    } ON_ERROR {}
    if (worker == 1 && dirty) CHECK(status == MAPPED_FILE_PARTIAL_WRITE && attempts == 1);
    else CHECK(status == MAPPED_FILE_OK && attempts == (worker == 1 ? 2u : 1u));
}

static void concurrent_writes(bool dirty)
{
    char paths[workers][32];
    int fds[workers];
    gate g = {};
    for (int i = 0; i < workers; ++i) {
        snprintf(paths[i], sizeof paths[i], "%s-write-%d", dirty ? "dirty" : "clean", i);
        fds[i] = fixture(paths[i]);
    }
#pragma omp parallel for num_threads(workers) schedule(static, 1)
    for (int worker = 0; worker < workers; ++worker) {
        CHECK(omp_get_num_threads() == workers && omp_get_thread_num() == worker);
        write_after_truncate(paths[worker], fds[worker], &g, worker, dirty);
    }
    for (int i = 0; i < workers; ++i) {
        struct stat st;
        uint8_t byte;
        CHECK(fstat(fds[i], &st) == 0 && st.st_size == (off_t)(i == 1 ? page : 2 * page));
        CHECK(pread(fds[i], &byte, 1, 0) == 1 && byte == 'A' + i);
        CHECK(close(fds[i]) == 0 && unlink(paths[i]) == 0);
    }
    puts(dirty ? "PASS dirty writer fault suppressed replay and other writers completed"
               : "PASS clean writer fault retried and other writers completed");
}

static void outer_scope_worker_fault(void)
{
    int fd = fixture("outer-read");
    // Fork before this process starts an OpenMP team or a mapped-file scope.
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        omp_set_dynamic(0);
        mapped_file_status result = MAPPED_FILE_OK;
        MAPPED_FILE_READ("outer-read", data, size, 0, result) {
            CHECK(size == 2 * page);
#pragma omp parallel for num_threads(workers) schedule(static, 1)
            for (int i = 0; i < workers; ++i) {
                CHECK(omp_get_num_threads() == workers && omp_get_thread_num() == i);
                if (i == 1) {
                    CHECK(ftruncate(fd, (off_t)page) == 0);
                    (void)((const volatile uint8_t *)data)[page];
                    abort();
                }
            }
        } ON_ERROR {}
        _Exit(2);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    CHECK(close(fd) == 0 && unlink("outer-read") == 0);
    puts("PASS a worker cannot borrow the outer read scope's fault guard");
}

static void outer_scope_write(void)
{
    int fd = fixture("outer-write");
    mapped_file_status worker_status[workers];
    mapped_file_status status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("outer-write", file_bytes, file_size, 0, status) {
#pragma omp parallel for num_threads(workers) schedule(static, 1)
        for (int i = 0; i < workers; ++i) {
            CHECK(omp_get_num_threads() == workers && omp_get_thread_num() == i);
            worker_status[i] = mapped_file_overwrite((size_t)i, "A", 1);
        }
    } ON_ERROR {}
    CHECK(status == MAPPED_FILE_OK && worker_status[0] == MAPPED_FILE_OK);
    for (int i = 1; i < workers; ++i) CHECK(worker_status[i] == MAPPED_FILE_UNAVAILABLE);
    uint8_t bytes[workers];
    CHECK(pread(fd, bytes, sizeof bytes, 0) == sizeof bytes && bytes[0] == 'A');
    for (int i = 1; i < workers; ++i) CHECK(bytes[i] == 0);
    CHECK(close(fd) == 0 && unlink("outer-write") == 0);
    puts("PASS a write scope only admits edits from its owner thread");
}

int main(void)
{
    alarm(25);
    struct rlimit no_core = {0, 0};
    CHECK(setrlimit(RLIMIT_CORE, &no_core) == 0);
    struct sigaction action = {.sa_handler = SIG_DFL};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGBUS, &action, nullptr) == 0);
    long native_page = sysconf(_SC_PAGESIZE);
    CHECK(native_page > 0);
    page = (size_t)native_page;
    char directory[48];
    snprintf(directory, sizeof directory, "openmp-scopes-%ld", (long)getpid());
    CHECK(mkdir(directory, 0700) == 0 && chdir(directory) == 0);

    outer_scope_worker_fault();
    omp_set_dynamic(0);
    concurrent_reads(false);
    concurrent_reads(true);
    concurrent_writes(false);
    concurrent_writes(true);
    outer_scope_write();
    CHECK(chdir("..") == 0 && rmdir(directory) == 0);
}
