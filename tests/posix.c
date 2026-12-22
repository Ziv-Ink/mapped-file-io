#if defined(__linux__)
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "mapped_file_io.h"
#include <errno.h>
#ifdef __APPLE__
#include <mach/vm_page_size.h>
#endif
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)
static mapped_file *file;
static mapped_read_batch batch = {0};
static const char *mode, *source_name, *lock_path;
static size_t threads = 1;
static int fd, request[2], reply[2];
static size_t page;
static atomic_bool held, release, faulting, done, waiting;
static volatile uint8_t byte;
static atomic_uint arrived, survivors;
static atomic_bool cut;
static unsigned selection;
static void *outside;
static bool is(const char *name) { return !strcmp(mode, name); }

static mapped_file_status touch(const uint8_t *p, size_t size, unsigned index)
{
    CHECK(size == page * 2);
    if (is("replace_read")) {
        CHECK(!rename(source_name, "replaced-input"));
        int replacement = open(source_name, O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(replacement >= 0 && write(replacement, "B", 1) == 1 && !close(replacement));
        CHECK(p[0] == 'A');
        return MAPPED_FILE_CHANGED; // The actual identity mismatch must win.
    }
    if (is("simultaneous")) {
        // Test-only rendezvous before the first mapped access. Every chosen
        // participant must enter before any of them can request a stop.
        ++arrived;
        if (!index) {
            while (arrived != 4) usleep(1000);
            CHECK(!ftruncate(fd, (off_t)page));
            cut = true;
        } else while (!cut) usleep(1000);
        if (selection & (1u << index)) {
            (void)*(const volatile uint8_t *)(p + page);
            _Exit(10);
        }
        CHECK(p[0] == 'A');
        ++survivors;
        return MAPPED_FILE_OK;
    }
    if (is("unrelated_sigbus")) {
        if (index) byte = *(volatile uint8_t *)outside;
        else raise(SIGBUS);
        _Exit(5);
    } else if (is("same_page_truncation")) {
        CHECK(!ftruncate(fd, (off_t)(page + 16)));
        byte = *(const volatile uint8_t *)(p + page + 64);
    } else if (is("same_size_regrowth")) {
        CHECK(!ftruncate(fd, 0) && !ftruncate(fd, (off_t)size));
        struct timespec times[2] = {{1234, 0}, {1234, 0}};
        CHECK(!futimens(fd, times));
    } else if (is("external_truncation")) {
        char signal_byte;
        CHECK(write(request[1], "x", 1) == 1 && read(reply[0], &signal_byte, 1) == 1);
        byte = *(const volatile uint8_t *)(p + page);
        _Exit(6);
    } else if (is("openmp") || is("reuse")) {
        CHECK(p[0] == 'A');
    } else if (index > 1) {
        _Exit(11); // No new claims are allowed after the other job faults.
    } else if (index == 0) {
        held = true;
        while (!release) usleep(1000);
    } else {
        while (!held) usleep(1000);
        CHECK(!ftruncate(fd, 0));
        faulting = true;
        byte = *(const volatile uint8_t *)(p + page);
        _Exit(7);
    }
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(touch, (unsigned, index));

typedef struct {
    unsigned calls[2];
    uint8_t output;
    bool fault;
} replay_case;

static mapped_file_status replay(const uint8_t *p, size_t size, replay_case *test, unsigned i)
{
    unsigned call = ++test->calls[i];
    if (!i) {
        // Reset results from the abandoned attempt before observing new data.
        test->output = 42;
        if (size == 2 * page) test->output = p[0];
    } else if (call == 1) {
        CHECK(size == page * 2 && !ftruncate(fd, (off_t)page));
        if (test->fault) {
            byte = *(const volatile uint8_t *)(p + page);
            _Exit(13);
        }
    }
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(replay, (replay_case *, test), (unsigned, i));

enum { replay_jobs = 2053 };
static atomic_uint replay_visits[replay_jobs];

static mapped_file_status replay_chunk(const uint8_t *p, size_t size, unsigned i)
{
    if (size == page) {
        CHECK(atomic_fetch_add(&replay_visits[i], 1) == 0);
    } else if (i == 7) {
        // Fault inside the first claimed range (jobs 4 through 67).
        CHECK(size == 2 * page && !ftruncate(fd, (off_t)page));
        cut = true;
        byte = *(const volatile uint8_t *)(p + page);
        _Exit(13);
    }
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(replay_chunk, (unsigned, i));

static void replay_reads(void)
{
    batch.reuse = true;
    for (unsigned test = 0; test < 3; ++test) {
        CHECK(!ftruncate(fd, (off_t)(2 * page)));
        replay_case replay_test = {.fault = test != 2};
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, replay, &replay_test, 0u));
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, replay, &replay_test, 1u));
        mapped_file_status s = mapped_file_execute_read_batch(file, &batch, test ? 1u : 0u, threads);
        CHECK(s == (test ? MAPPED_FILE_OK : MAPPED_FILE_CHANGED));
        CHECK(batch.private_arena && !mapped_read_batch_size(&batch));
        CHECK(replay_test.calls[0] == (test ? 2u : 1u));
        CHECK(replay_test.calls[1] == replay_test.calls[0]);
        CHECK(replay_test.output == (test ? 42 : 'A'));
    }
    CHECK(!ftruncate(fd, (off_t)(2 * page)));
    for (unsigned i = 0; i < replay_jobs; ++i)
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, replay_chunk, i));
    CHECK(!mapped_file_execute_read_batch(file, &batch, 1, 4));
    CHECK(cut);
    for (unsigned i = 0; i < replay_jobs; ++i) CHECK(replay_visits[i] == 1);
    mapped_read_batch_free(&batch);
}

static void queue(unsigned i)
{
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, touch, i));
}

static void *run_batch(void *ptr)
{
    mapped_file_status s = mapped_file_execute_read_batch(file, &batch, 0, threads);
    CHECK(s == (is("drain") ? MAPPED_FILE_CHANGED : MAPPED_FILE_OK));
    done = true;
#ifndef __ANDROID__
    pthread_testcancel();
#endif
    return ptr;
}

static void *refresh(void *ptr)
{
    waiting = true;
    CHECK(!mapped_file_refresh(file));
    waiting = false;
    return ptr;
}

static void unrelated(const char *path)
{
    for (unsigned i = 0; i < 2; ++i) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            struct rlimit no_core = {0, 0};
            CHECK(!setrlimit(RLIMIT_CORE, &no_core));
            int other = open("unrelated-other", O_CREAT | O_RDWR | O_TRUNC, 0600);
            CHECK(other >= 0 && !unlink("unrelated-other"));
            outside = mmap(nullptr, page, PROT_READ, MAP_SHARED, other, 0);
            CHECK(outside != MAP_FAILED);
            CHECK(lock_path ? !mapped_file_executor_set_lock_path(lock_path) : !mapped_file_executor_set_single_instance());
            CHECK(!mapped_file_open(&file, path, "mfio-unused.bak"));

            queue(i);
            (void)mapped_file_execute_read_batch(file, &batch, 0, threads);
            _Exit(8);
        }
        int status;
        CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    }
}

#ifdef _OPENMP
static thread_local int interrupt_fd = -1;
bool mapped_file_test_fail(const char *point, size_t offset, size_t length)
{
    (void)offset;
    (void)length;
    if (interrupt_fd >= 0 && !strcmp(point, "editing")) {
        CHECK(!ftruncate(interrupt_fd, 0));
        interrupt_fd = -1;
    }
    return false;
}

static mapped_file_status interrupt_read(const uint8_t *p, size_t n, int descriptor)
{
    CHECK(n == page && !ftruncate(descriptor, 0));
    (void)*(const volatile uint8_t *)p;
    _Exit(12);
}
MAPPED_READ_DEFINE_CALLBACK(interrupt_read, (int, descriptor));

static void interrupted_scope(bool write_case)
{
    char name[] = "omp-XXXXXX";
    int descriptor = mkstemp(name);
    CHECK(descriptor >= 0 && !ftruncate(descriptor, (off_t)page));
    mapped_file *f;
    char backup[sizeof name + sizeof ".bak"];
    CHECK(snprintf(backup, sizeof backup, "%s.bak", name) > 0);
    CHECK(!mapped_file_open(&f, name, backup));
    if (write_case) {
        mapped_edit_batch b = {0};

        CHECK(!mapped_edit_batch_add_overwrite(&b, 0, "A", 1));
        interrupt_fd = descriptor;
        CHECK(mapped_file_execute_edit_batch(f, &b) == MAPPED_FILE_WRITE_UNCONFIRMED && interrupt_fd == -1);
        CHECK(!mapped_file_close(f, true));
        int staged = open(backup, O_RDONLY);
        char first;
        CHECK(staged >= 0 && read(staged, &first, 1) == 1 && first == 'A');
        CHECK(!close(staged) && !unlink(backup));
        CHECK(!mapped_file_open(&f, name, backup));
        mapped_edit_batch_free(&b);
    } else {
        mapped_read_batch b = {0};

        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, interrupt_read, descriptor));
        CHECK(mapped_file_execute_read_batch(f, &b, 0, threads) == MAPPED_FILE_CHANGED);
        mapped_read_batch_free(&b);
    }
    CHECK(!ftruncate(descriptor, (off_t)page) && !mapped_file_refresh(f));
    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "A", 1));
    char c;
    CHECK(pread(descriptor, &c, 1, 0) == 1 && c == 'A');
    mapped_file_close(f, true);
    CHECK(!close(descriptor) && !unlink(name));
}
#endif

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    mode = argv[1];
    page = (size_t)sysconf(_SC_PAGESIZE);
#ifdef __APPLE__
    // Rosetta can expose 4 KiB user pages on a 16 KiB kernel. A truncation
    // inside the last kernel page can leave the next user page readable.
    if (page < vm_kernel_page_size) page = vm_kernel_page_size;
#endif
    char path[128];
    snprintf(path, sizeof path, "posix-%ld", (long)getpid());
    source_name = path;
    fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, (off_t)(2 * page)) && write(fd, "A", 1) == 1);
    lock_path = getenv("MFIO_SIGNAL_LOCK_PATH");
    if (is("unrelated_sigbus")) {
        unrelated(path);
        CHECK(!close(fd) && !unlink(path));
        return 0;
    }
    CHECK(lock_path ? !mapped_file_executor_set_lock_path(lock_path) : !mapped_file_executor_set_single_instance());
    pid_t child = -1;
    if (is("external_truncation")) {
        CHECK(!pipe(request) && !pipe(reply));
        child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(!close(request[1]) && !close(reply[0]));
            char token;
            CHECK(read(request[0], &token, 1) == 1 && !ftruncate(fd, (off_t)page));
            CHECK(write(reply[1], "x", 1) == 1);
            _Exit(0);
        }
        CHECK(!close(request[0]) && !close(reply[1]));
    }
    threads = is("simultaneous") ? 4 : is("replay") ? 1 : 2;
    CHECK(!mapped_file_open(&file, path, "ro.bak"));

    // Fault, replacement and permission checks must still run on a warm view.
    const char *scenario = mode;
    mode = "reuse";
    // Workers must unblock SIGBUS even when they inherit a blocked mask.
    sigset_t mask, old;
    CHECK(!sigemptyset(&mask) && !sigaddset(&mask, SIGBUS));
    CHECK(!pthread_sigmask(SIG_BLOCK, &mask, &old));
    queue(0);
    CHECK(mapped_file_execute_read_batch(file, &batch, 0, threads) == MAPPED_FILE_GUARD_FAILED);
    CHECK(!pthread_sigmask(SIG_SETMASK, &old, nullptr));
    queue(0);
    CHECK(!mapped_file_execute_read_batch(file, &batch, 0, threads));
    mode = scenario;
    if (is("replay")) replay_reads();
    else if (is("replace_read")) {
        queue(0);
        CHECK(mapped_file_execute_read_batch(file, &batch, 0, threads) == MAPPED_FILE_REPLACED);
        queue(0);
        CHECK(mapped_file_execute_read_batch(file, &batch, 0, threads) == MAPPED_FILE_INVALID_STATE);
        CHECK(!mapped_file_refresh(file) && !unlink("replaced-input"));
    } else if (is("simultaneous")) {
        for (selection = 1; selection <= 15; ++selection) {
            arrived = survivors = 0;
            cut = false;
            for (unsigned i = 0; i < 4; ++i) queue(i);
            CHECK(mapped_file_execute_read_batch(file, &batch, 0, threads) == MAPPED_FILE_CHANGED);
            unsigned alive = 0;
            for (unsigned i = 0; i < 4; ++i) if (!(selection & (1u << i))) ++alive;
            CHECK(arrived == 4 && survivors == alive);
            CHECK(!ftruncate(fd, (off_t)(page * 2)) && !mapped_file_refresh(file));
        }
        mode = "reuse";
        queue(0);
        CHECK(!mapped_file_execute_read_batch(file, &batch, 0, threads));
        mode = "simultaneous";
    } else if (is("drain") || is("cancel")) {
        pthread_t caller, observer;
        queue(0);
        if (is("drain")) { queue(1); queue(2); }
        CHECK(!pthread_create(&caller, nullptr, run_batch, nullptr));
        while (!held || (is("drain") && !faulting)) usleep(1000);
        CHECK(!pthread_create(&observer, nullptr, refresh, nullptr));
        while (!waiting) usleep(1000);
#ifndef __ANDROID__
        if (is("cancel")) CHECK(!pthread_cancel(caller));
#endif
        usleep(20000);
        CHECK(!done && waiting);
        release = true;
        void *result;
        CHECK(!pthread_join(caller, &result) && !pthread_join(observer, nullptr) && !waiting);
#ifndef __ANDROID__
        if (is("cancel")) CHECK(result == PTHREAD_CANCELED);
#endif
    } else if (is("permissions")) {
        if (geteuid() != 0) {
            CHECK(!chmod(path, 0000));
            queue(0);
            CHECK(mapped_file_execute_read_batch(file, &batch, 3, threads) == MAPPED_FILE_IO_ERROR && errno == EACCES);
            CHECK(!chmod(path, 0400));
            mode = "reuse";
            queue(0);
            CHECK(!mapped_file_execute_read_batch(file, &batch, 0, threads));
            CHECK(access("ro.bak", F_OK) == -1 && errno == ENOENT);
            CHECK(mapped_file_execute_atomic_overwrite(file, 0, "X", 1) == MAPPED_FILE_IO_ERROR && errno == EACCES);
            CHECK(!chmod(path, 0600));
            queue(0);
            CHECK(!mapped_file_execute_read_batch(file, &batch, 0, threads));

            char original[sizeof path + sizeof ".old"];
            snprintf(original, sizeof original, "%s.old", path);
            CHECK(!rename(path, original));
            int replacement = open(path, O_CREAT | O_EXCL | O_WRONLY, 0000);
            CHECK(replacement >= 0 && !close(replacement));
            queue(0);
            CHECK(mapped_file_execute_read_batch(file, &batch, 3, threads) == MAPPED_FILE_REPLACED);
            CHECK(!unlink(path) && !rename(original, path));
            queue(0);
            CHECK(mapped_file_execute_read_batch(file, &batch, 0, threads) == MAPPED_FILE_INVALID_STATE);
            CHECK(!mapped_file_refresh(file));

            CHECK(!rename(path, original));
            replacement = open(path, O_CREAT | O_EXCL | O_WRONLY, 0400);
            CHECK(replacement >= 0 && !close(replacement));
            CHECK(mapped_file_execute_atomic_overwrite(file, 0, "X", 1) == MAPPED_FILE_REPLACED);
            CHECK(!unlink(path) && !rename(original, path));
            queue(0);
            CHECK(mapped_file_execute_read_batch(file, &batch, 0, threads) == MAPPED_FILE_INVALID_STATE);
            CHECK(!mapped_file_refresh(file));
            queue(0);
            CHECK(!mapped_file_execute_read_batch(file, &batch, 0, threads));
            mode = "permissions";
        }
#ifdef _OPENMP
    } else if (is("openmp") || is("reuse")) {
#pragma omp parallel for num_threads(4)
        for (int i = 0; i < 64; ++i) {
            mapped_read_batch local = {0};
            CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&local, touch, 0u));
            CHECK(!mapped_file_execute_read_batch(file, &local, 0, threads));
            interrupted_scope(i % 2 == 0);
        }
#endif
    } else {
        queue(0);
        CHECK(mapped_file_execute_read_batch(file, &batch, 0, threads) == MAPPED_FILE_CHANGED);
        if (child > 0) {
            int status;
            CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
            CHECK(!close(request[1]) && !close(reply[0]));
        }
        CHECK(!mapped_file_refresh(file));
    }
    mapped_read_batch_free(&batch);
    mapped_file_close(file, true);
    CHECK(!mapped_file_executor_shutdown() && !close(fd) && !unlink(path));
    printf("PASS %s\n", mode);
}
