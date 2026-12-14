#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "../mapped_file_io.h"
#include <errno.h>
#include <fcntl.h>
#ifdef __APPLE__
#include <sys/file.h>
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d, errno %d: %s\n", __LINE__, errno, #x); abort(); } } while (0)
static size_t page;

static int fixture(const char *path, size_t length)
{
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && ftruncate(fd, (off_t)length) == 0);
    CHECK(pwrite(fd, "H", 1, 0) == 1);
    return fd;
}

static void same_page_truncation(void)
{
    size_t before = page + 128, after = page + 16, past_eof = page + 64;
    int read_fd = fixture("read", before);
    int write_fd = fixture("write", before);
    volatile bool touched = false;
    mapped_file_status read_status = MAPPED_FILE_OK;
    MAPPED_FILE_READ("read", data, size, 1, read_status) {
        CHECK(size == before && ftruncate(read_fd, (off_t)after) == 0);
        // Access remains in the last mapped page, but its byte is beyond EOF.
        (void)((const volatile uint8_t *)data)[past_eof];
        touched = true;
    } ON_ERROR {}
    CHECK(touched && read_status == MAPPED_FILE_CHANGED);

    mapped_file_status write_status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("write", write_status) {
        CHECK(ftruncate(write_fd, (off_t)after) == 0);
        CHECK(mapped_file_overwrite(past_eof, "X", 1) == MAPPED_FILE_OK);
    }
    CHECK(write_status == MAPPED_FILE_CHANGED);
    struct stat st;
    char first;
    CHECK(fstat(write_fd, &st) == 0 && st.st_size == (off_t)after);
    CHECK(pread(write_fd, &first, 1, 0) == 1 && first == 'H');
    mapped_file_status fresh = MAPPED_FILE_OK;
    MAPPED_FILE_READ("write", data, size, 0, fresh) {
        CHECK(size == after && data[0] == 'H');
    } ON_ERROR {}
    CHECK(fresh == MAPPED_FILE_OK);
    CHECK(close(read_fd) == 0 && close(write_fd) == 0);
    CHECK(unlink("read") == 0 && unlink("write") == 0);
    puts("PASS last-page access beyond a shortened EOF without SIGBUS");
}

static void same_size_regrowth(void)
{
    const size_t length = 2 * page;
    const struct timespec original[2] = {{.tv_sec = 1600000000}, {.tv_sec = 1600000000}};
    const struct timespec changed[2] = {{.tv_sec = 1600000001}, {.tv_sec = 1600000001}};
    for (unsigned keep_timestamp = 0; keep_timestamp < 2; ++keep_timestamp) {
        const char *path = keep_timestamp ? "same-mtime" : "changed-mtime";
        int fd = fixture(path, length);
        CHECK(pwrite(fd, "A", 1, (off_t)(length - 1)) == 1 && futimens(fd, original) == 0);
        mapped_file_status result = MAPPED_FILE_OK;
        MAPPED_FILE_READ(path, data, size, 0, result) {
            const volatile uint8_t *view = data;
            CHECK(size == length && view[0] == 'H' && view[length - 1] == 'A');
            CHECK(ftruncate(fd, (off_t)page) == 0 && ftruncate(fd, (off_t)length) == 0);
            CHECK(pwrite(fd, "J", 1, 0) == 1 && pwrite(fd, "B", 1, (off_t)(length - 1)) == 1);
            CHECK(futimens(fd, keep_timestamp ? original : changed) == 0);
            CHECK(view[length - 1] == 'B');
        } ON_ERROR {}
        // Equal identity, size and mtime are the validation limit of a read scope.
        CHECK(result == (keep_timestamp ? MAPPED_FILE_OK : MAPPED_FILE_CHANGED));
        mapped_file_status fresh = MAPPED_FILE_OK;
        MAPPED_FILE_READ(path, data, size, 0, fresh) {
            CHECK(size == length && data[0] == 'J' && data[length - 1] == 'B');
        } ON_ERROR {}
        CHECK(fresh == MAPPED_FILE_OK && close(fd) == 0 && unlink(path) == 0);
    }
    puts("PASS shrink/regrow detects a new mtime and demonstrates the restored-mtime limit");
}

static void external_truncation(void)
{
    int fd = fixture("external", 3 * page);
    int request[2], complete[2];
    CHECK(pipe(request) == 0 && pipe(complete) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    char token = 'x';
    if (child == 0) {
        close(request[1]);
        close(complete[0]);
        if (read(request[0], &token, 1) != 1 || ftruncate(fd, (off_t)page) != 0 ||
            write(complete[1], &token, 1) != 1) _Exit(2);
        _Exit(0);
    }
    CHECK(close(request[0]) == 0 && close(complete[1]) == 0);
    volatile unsigned attempts = 0;
    mapped_file_status result = MAPPED_FILE_OK;
    MAPPED_FILE_READ("external", data, size, 1, result) {
        if (++attempts == 1) {
            CHECK(size == 3 * page);
            CHECK(write(request[1], "x", 1) == 1 && read(complete[0], &token, 1) == 1);
            (void)((const volatile uint8_t *)data)[2 * page];
            abort();
        }
        CHECK(size == page && data[0] == 'H');
    } ON_ERROR {}
    CHECK(result == MAPPED_FILE_OK && attempts == 2);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(close(request[1]) == 0 && close(complete[0]) == 0 && close(fd) == 0);
    CHECK(unlink("external") == 0);
    puts("PASS real SIGBUS and retry after truncation by a child process");
}

static void unrelated_sigbus(void)
{
    int guarded = fixture("guarded", page);
    for (unsigned paging_fault = 0; paging_fault < 2; ++paging_fault) {
        int other_fd = fixture("other", page);
        pid_t child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            void *other = mmap(nullptr, page, PROT_READ, MAP_SHARED, other_fd, 0);
            CHECK(other != MAP_FAILED && ftruncate(other_fd, 0) == 0);
            mapped_file_status result = MAPPED_FILE_OK;
            MAPPED_FILE_READ("guarded", data, size, 0, result) {
                CHECK(size == page && data[0] == 'H');
                if (paging_fault) (void)*(const volatile uint8_t *)other;
                else CHECK(raise(SIGBUS) == 0);
                _Exit(3);
            } ON_ERROR {}
            _Exit(4);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
        CHECK(close(other_fd) == 0 && unlink("other") == 0);
    }
    CHECK(close(guarded) == 0 && unlink("guarded") == 0);
    puts("PASS raised SIGBUS and a paging fault outside the guarded mapping stay fatal");
}

// Start the child before the dispatcher opens any handles. Its independent
// descriptor probes the actual kernel lock and observes publication timing.
static void external_writer_lock(void)
{
    int fd = fixture("locked", 1);
    int request[2], reply[2];
    CHECK(pipe(request) == 0 && pipe(reply) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    char token;
    if (!child) {
        CHECK(close(request[1]) == 0 && close(reply[0]) == 0);
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            CHECK(read(request[0], &token, 1) == 1);
#ifdef __APPLE__
            int rc = flock(fd, LOCK_EX | LOCK_NB);
#else
            struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
            int rc = fcntl(fd, F_OFD_SETLK, &lock);
#endif
            if (!attempt) CHECK(rc == -1 && (errno == EAGAIN || errno == EACCES));
            else CHECK(rc == 0);
            char bytes[4];
            ssize_t n = pread(fd, bytes, sizeof bytes, 0);
            if (!attempt) CHECK(n == 1 && bytes[0] == 'H');
            else CHECK(n == 3 && memcmp(bytes, "HIJ", 3) == 0);
            CHECK(write(reply[1], "x", 1) == 1);
        }
        _exit(0);
    }
    mapped_file_status status;
    CHECK(close(request[0]) == 0 && close(reply[1]) == 0);
    MAPPED_FILE_WRITE("locked", status) {
        CHECK(mapped_file_insert(1, "I", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_insert(1, "J", 1) == MAPPED_FILE_OK);
        CHECK(write(request[1], "x", 1) == 1 && read(reply[0], &token, 1) == 1);
    }
    CHECK(status == MAPPED_FILE_OK);
    CHECK(write(request[1], "x", 1) == 1 && read(reply[0], &token, 1) == 1);
    int result;
    CHECK(waitpid(child, &result, 0) == child && WIFEXITED(result) && WEXITSTATUS(result) == 0);
    CHECK(close(request[1]) == 0 && close(reply[0]) == 0);
    CHECK(close(fd) == 0 && unlink("locked") == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    alarm(25);
    struct rlimit no_core = {0, 0};
    CHECK(setrlimit(RLIMIT_CORE, &no_core) == 0);
    struct sigaction action = {.sa_handler = SIG_DFL};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGBUS, &action, nullptr) == 0);
    long native_page = sysconf(_SC_PAGESIZE);
    CHECK(native_page > 128);
    page = (size_t)native_page;
    char directory[48];
    snprintf(directory, sizeof directory, "truncation-edges-%ld", (long)getpid());
    CHECK(mkdir(directory, 0700) == 0 && chdir(directory) == 0);
    if (strcmp(argv[1], "same_page_truncation") == 0) same_page_truncation();
    else if (strcmp(argv[1], "same_size_regrowth") == 0) same_size_regrowth();
    else if (strcmp(argv[1], "external_truncation") == 0) external_truncation();
    else if (strcmp(argv[1], "unrelated_sigbus") == 0) unrelated_sigbus();
    else if (strcmp(argv[1], "external_writer_lock") == 0) external_writer_lock();
    else abort();
    CHECK(chdir("..") == 0 && rmdir(directory) == 0);
}
