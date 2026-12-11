#include "../mapped_file_io.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
static size_t page;

static void make_file(const char *name, size_t size)
{
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0 && ftruncate(fd, (off_t)size) == 0 && close(fd) == 0);
}

typedef struct {
    int ready_fd, release_fd;
} slot_gate;

static void *park_after_read(void *arg)
{
    const slot_gate *gate = arg;
    MAPPED_FILE_READ("slots", status) { CHECK(size == 1); } MAPPED_FILE_END();
    CHECK(status == MAPPED_FILE_OK);
    char token;
    CHECK(write(gate->ready_fd, "r", 1) == 1);
    CHECK(read(gate->release_fd, &token, 1) == 1);
    return nullptr;
}

// Run before this thread's first scope so the workers can claim all 32 slots.
static void checkpoint_capacity(void)
{
    make_file("slots", 1);
    int ready[2], first[2], others[2];
    CHECK(pipe(ready) == 0 && pipe(first) == 0 && pipe(others) == 0);
    slot_gate first_gate = {ready[1], first[0]}, other_gate = {ready[1], others[0]};
    pthread_t threads[32];
    for (size_t i = 0; i < 32; ++i) {
        CHECK(pthread_create(&threads[i], nullptr, park_after_read,
                             i == 0 ? &first_gate : &other_gate) == 0);
    }
    for (size_t i = 0; i < 32; ++i) {
        char token;
        CHECK(read(ready[0], &token, 1) == 1);
    }
    MAPPED_FILE_READ("slots", full) { abort(); } MAPPED_FILE_END();
    CHECK(full == MAPPED_FILE_UNAVAILABLE);
    CHECK(write(first[1], "x", 1) == 1 && pthread_join(threads[0], nullptr) == 0);
    MAPPED_FILE_READ("slots", reused) { CHECK(size == 1); } MAPPED_FILE_END();
    CHECK(reused == MAPPED_FILE_OK);
    for (size_t i = 1; i < 32; ++i) CHECK(write(others[1], "x", 1) == 1);
    for (size_t i = 1; i < 32; ++i) CHECK(pthread_join(threads[i], nullptr) == 0);
    for (size_t i = 0; i < 2; ++i) {
        CHECK(close(ready[i]) == 0 && close(first[i]) == 0 && close(others[i]) == 0);
    }
    CHECK(unlink("slots") == 0);
}

typedef struct {
    const char *path;
    bool write;
    uint8_t value;
    mapped_file_status expected;
    atomic_bool started, entered, finish;
    pthread_t thread;
} job;

static void hold(job *j)
{
    atomic_store(&j->entered, true);
    while (!atomic_load(&j->finish)) sched_yield();
}

static void *worker(void *arg)
{
    job *j = arg;
    atomic_store(&j->started, true);
    if (j->write) {
        MAPPED_FILE_WRITE(j->path, f) { hold(j); mapped_file_overwrite(0, &j->value, 1); } MAPPED_FILE_END();
        CHECK(f == j->expected);
    } else {
        MAPPED_FILE_READ(j->path, f) { hold(j); CHECK(size > 0); j->value = data[0]; } MAPPED_FILE_END();
        CHECK(f == j->expected);
    }
    return nullptr;
}

static void start(job *j)
{
    CHECK(pthread_create(&j->thread, nullptr, worker, j) == 0);
    while (!atomic_load(&j->started)) sched_yield();
}

static void entered(job *j)
{
    while (!atomic_load(&j->entered)) sched_yield();
}

static void finish(job *j)
{
    atomic_store(&j->finish, true);
    CHECK(pthread_join(j->thread, nullptr) == 0);
}

static void expect_blocked(job *j)
{
    const struct timespec delay = {.tv_nsec = 30000000};
    nanosleep(&delay, nullptr);
    CHECK(!atomic_load(&j->entered));
}

static void concurrency(void)
{
    make_file("a", page);
    const char *alias = "alias";
    if (link("a", alias) == 0) {
        puts("alias fixture: hard link");
    } else {
        CHECK(errno == EACCES || errno == EPERM || errno == EOPNOTSUPP);
        if (symlink("a", alias) == 0) {
            puts("alias fixture: symbolic link");
        } else {
            CHECK(errno == EACCES || errno == EPERM || errno == EOPNOTSUPP);
            alias = "./a";
            puts("alias fixture: alternate path spelling");
        }
    }
    make_file("b", page);
    job r1 = {.path="a"}, r2 = {.path="a"};
    job w1 = {.path=alias, .write=true}, w2 = {.path="a", .write=true, .value=2};
    job other = {.path="b", .write=true}, late = {.path="a"};
    start(&r1); entered(&r1);
    start(&r2); entered(&r2);
    start(&w1); expect_blocked(&w1);
    job more = {.path="a"};
    start(&more); expect_blocked(&more);
    finish(&r1); expect_blocked(&w1);
    finish(&r2); entered(&w1); expect_blocked(&more);
    start(&w2); expect_blocked(&w2);
    start(&late); expect_blocked(&late);
    start(&other); entered(&other); finish(&other);
    finish(&w1);
    atomic_store(&late.finish, true);
    finish(&w2); finish(&late); finish(&more);
    CHECK(late.value == 2 && more.value == 2);
    MAPPED_FILE_READ("a", f) { CHECK(data[0] == 2); } MAPPED_FILE_END();
    CHECK(f == MAPPED_FILE_OK);
    if (strcmp(alias, "./a") != 0) CHECK(unlink(alias) == 0);
    CHECK(unlink("a") == 0 && unlink("b") == 0);
}

static void queued_writer_failure(void)
{
    make_file("removed", 1);
    job holder = {.path="removed", .expected=MAPPED_FILE_IO_ERROR};
    job writer = {.path="removed", .write=true, .expected=MAPPED_FILE_IO_ERROR};
    job late = {.path="removed", .expected=MAPPED_FILE_IO_ERROR};
    start(&holder); entered(&holder);
    start(&writer); expect_blocked(&writer);
    start(&late); expect_blocked(&late);
    CHECK(unlink("removed") == 0);
    finish(&holder); finish(&writer); finish(&late);
    CHECK(!atomic_load(&writer.entered));
}

static void early_return(void)
{
    MAPPED_FILE_WRITE("edit", f) { mapped_file_overwrite(0, (uint8_t[]){7}, 1); return; } MAPPED_FILE_END();
    abort();
}

static void scope_and_faults(void)
{
    make_file("edit", page * 2);
    early_return();
    MAPPED_FILE_READ("edit", outer) {
        CHECK(data[0] == 7);
        MAPPED_FILE_WRITE("different-missing-file", inner) { abort(); } MAPPED_FILE_END();
        CHECK(inner == MAPPED_FILE_NESTED);
    } MAPPED_FILE_END();
    CHECK(outer == MAPPED_FILE_OK);

    job old = {.path="edit", .expected=MAPPED_FILE_CHANGED};
    start(&old); entered(&old);
    CHECK(truncate("edit", (off_t)page) == 0);
    MAPPED_FILE_READ("edit", bad) {
        CHECK(size == page * 2);
        (void)((const volatile uint8_t *)data)[page];
        abort();
    } MAPPED_FILE_END();
    CHECK(bad == MAPPED_FILE_FAULT);
    job waiting = {.path="edit"};
    start(&waiting);
    expect_blocked(&waiting);
    finish(&old);
    entered(&waiting);
    finish(&waiting);
    MAPPED_FILE_READ("edit", fresh) { CHECK(size == page && data[0] == 7); } MAPPED_FILE_END();
    CHECK(fresh == MAPPED_FILE_OK);
    MAPPED_FILE_WRITE("edit", bad_write) {
        CHECK(truncate("edit", 0) == 0);
        mapped_file_overwrite(0, (uint8_t[]){1}, 1);
        abort();
    } MAPPED_FILE_END();
    CHECK(bad_write == MAPPED_FILE_FAULT);
    MAPPED_FILE_READ("edit", empty) { CHECK(size == 0 && data == nullptr); } MAPPED_FILE_END();
    CHECK(empty == MAPPED_FILE_OK && truncate("edit", 1) == 0);
    MAPPED_FILE_READ("edit", grown) { CHECK(size == 1); } MAPPED_FILE_END();
    CHECK(grown == MAPPED_FILE_OK && unlink("edit") == 0);
}

static void retry_faults(void)
{
    volatile unsigned attempts = 0;
    unsigned path_calls = 0, budget_calls = 0;
    make_file("retry", 2 * page);
    MAPPED_FILE_READ((++path_calls, "retry"), refreshed, (++budget_calls, 1)) {
        if (++attempts == 1) {
            CHECK(size == 2 * page && truncate("retry", (off_t)page) == 0);
            (void)((const volatile uint8_t *)data)[page];
            abort();
        }
        CHECK(size == page && data[0] == 0);
    } MAPPED_FILE_END();
    CHECK(refreshed == MAPPED_FILE_OK && attempts == 2 && path_calls == 1 && budget_calls == 1);

    CHECK(unlink("retry") == 0);
    make_file("budget", 4 * page);
    attempts = 0;
    MAPPED_FILE_READ("budget", exhausted, 2) {
        ++attempts;
        CHECK(size >= page && truncate("budget", (off_t)(size - page)) == 0);
        (void)((const volatile uint8_t *)data)[size - 1];
        abort();
    } MAPPED_FILE_END();
    CHECK(exhausted == MAPPED_FILE_FAULT && attempts == 3);

    attempts = 0;
    MAPPED_FILE_WRITE("budget", clean, 1) {
        if (++attempts == 1) {
            // White-box fixture: insert stages its source before mutating the file.
            const uint8_t *source = mfio_lease.bytes;
            CHECK(truncate("budget", 0) == 0);
            (void)mapped_file_insert(0, source, 1);
            abort();
        }
        CHECK(mapped_file_insert(0, "X", 1) == MAPPED_FILE_OK);
    } MAPPED_FILE_END();
    CHECK(clean == MAPPED_FILE_OK && attempts == 2);

    make_file("dirty", 2 * page);
    attempts = 0;
    MAPPED_FILE_WRITE("dirty", modified, 2) {
        ++attempts;
        CHECK(mapped_file_insert(0, "A", 1) == MAPPED_FILE_OK);
        CHECK(truncate("dirty", (off_t)page) == 0);
        (void)mapped_file_overwrite(page, "B", 1);
        abort();
    } MAPPED_FILE_END();
    CHECK(modified == MAPPED_FILE_FAULT && attempts == 1);
    MAPPED_FILE_READ("dirty", check) { CHECK(size == page && data[0] == 'A'); } MAPPED_FILE_END();
    CHECK(check == MAPPED_FILE_OK);
    attempts = 0;
    MAPPED_FILE_WRITE("dirty", invalid, 3) {
        ++attempts;
        CHECK(mapped_file_erase(page, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    } MAPPED_FILE_END();
    CHECK(invalid == MAPPED_FILE_INVALID_ARGUMENT && attempts == 1);
    CHECK(unlink("dirty") == 0 && unlink("budget") == 0);
}

static void set_time(const char *path, time_t seconds)
{
    struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_sec = seconds}};
    CHECK(utimensat(AT_FDCWD, path, times, 0) == 0);
}

static void validation(void)
{
    make_file("checked", page);
    MAPPED_FILE_READ("checked", before) { set_time("checked", 1600000000); } MAPPED_FILE_END();
    CHECK(before == MAPPED_FILE_CHANGED);
    MAPPED_FILE_READ("checked", baseline) { CHECK(size == page); } MAPPED_FILE_END();
    CHECK(baseline == MAPPED_FILE_OK);
    set_time("checked", 1600000001);
    MAPPED_FILE_WRITE("checked", upgrade) { abort(); } MAPPED_FILE_END();
    CHECK(upgrade == MAPPED_FILE_CHANGED); // cached read-only entry
    MAPPED_FILE_WRITE("checked", warm) { mapped_file_overwrite(0, (uint8_t[]){42}, 1); } MAPPED_FILE_END();
    CHECK(warm == MAPPED_FILE_OK);
    MAPPED_FILE_READ("checked", own) { CHECK(data[0] == 42); } MAPPED_FILE_END();
    CHECK(own == MAPPED_FILE_OK);
    set_time("checked", 1600000002);
    MAPPED_FILE_WRITE("checked", stale) { abort(); } MAPPED_FILE_END();
    CHECK(stale == MAPPED_FILE_CHANGED); // cached writable entry
    make_file("replacement", page);
    MAPPED_FILE_WRITE("checked", replaced) {
        mapped_file_overwrite(0, (uint8_t[]){7}, 1);
        CHECK(rename("replacement", "checked") == 0);
    } MAPPED_FILE_END();
    CHECK(replaced == MAPPED_FILE_CHANGED);
    MAPPED_FILE_READ("checked", resize) {
        CHECK(data[0] == 0);
        CHECK(truncate("checked", 1) == 0);
    } MAPPED_FILE_END();
    CHECK(resize == MAPPED_FILE_CHANGED);
    MAPPED_FILE_READ("checked", gone) {
        CHECK(size == 1 && unlink("checked") == 0);
    } MAPPED_FILE_END();
    CHECK(gone == MAPPED_FILE_IO_ERROR && errno == ENOENT);

    make_file("cached", 8);
    MAPPED_FILE_READ("cached", primed) { CHECK(size == 8); } MAPPED_FILE_END();
    CHECK(primed == MAPPED_FILE_OK);
    make_file("new-file", 16);
    CHECK(rename("new-file", "cached") == 0);
    size_t observed = 0;
    MAPPED_FILE_READ("cached", old) { observed = size; } MAPPED_FILE_END();
    CHECK(old == MAPPED_FILE_CHANGED && observed == 8);
    MAPPED_FILE_READ("cached", fresh) { observed = size; } MAPPED_FILE_END();
    CHECK(fresh == MAPPED_FILE_OK && observed == 16 && unlink("cached") == 0);
}

static void edits(void)
{
    make_file("ops", 0);
    CHECK(mapped_file_insert(0, "x", 1) == MAPPED_FILE_UNAVAILABLE);
    MAPPED_FILE_WRITE("ops", first) {
        CHECK(mapped_file_insert(0, "abcd", 4) == MAPPED_FILE_OK);
        CHECK(mapped_file_insert(2, "XYZ", 3) == MAPPED_FILE_OK);
        CHECK(mapped_file_erase(1, 2) == MAPPED_FILE_OK); // aYZcd
        CHECK(mapped_file_overwrite(1, "12", 2) == MAPPED_FILE_OK);
        CHECK(mapped_file_atomic_overwrite("ops", 0, "x", 1) == MAPPED_FILE_NESTED);
    } MAPPED_FILE_END();
    CHECK(first == MAPPED_FILE_OK);
    MAPPED_FILE_READ("ops", readback) {
        CHECK(size == 5 && memcmp(data, "a12cd", 5) == 0);
        CHECK(mapped_file_erase(0, 1) == MAPPED_FILE_UNAVAILABLE);
    } MAPPED_FILE_END();
    CHECK(readback == MAPPED_FILE_OK);
    CHECK(link("ops", "ops-hard") == 0 || errno == EPERM || errno == EACCES ||
          errno == EOPNOTSUPP);
    const char *alias = access("ops-hard", F_OK) == 0 ? "ops-hard" : "./ops";
    MAPPED_FILE_READ(alias, before) { CHECK(size == 5); } MAPPED_FILE_END();
    CHECK(before == MAPPED_FILE_OK);
    MAPPED_FILE_WRITE("ops", partial) {
        mapped_file_insert(5, "!", 1);
        CHECK(mapped_file_erase(4, SIZE_MAX) == MAPPED_FILE_INVALID_ARGUMENT);
        CHECK(mapped_file_insert(0, "oops", 4) == MAPPED_FILE_INVALID_ARGUMENT);
    } MAPPED_FILE_END();
    CHECK(partial == MAPPED_FILE_INVALID_ARGUMENT);
    MAPPED_FILE_READ(alias, updated) { CHECK(size == 6 && memcmp(data, "a12cd!", 6) == 0); } MAPPED_FILE_END();
    CHECK(updated == MAPPED_FILE_OK);
    MAPPED_FILE_WRITE("ops", reset) {
        mapped_file_erase(0, 6);
        mapped_file_insert(0, "abcdefghijklm", 13);
    } MAPPED_FILE_END();
    CHECK(reset == MAPPED_FILE_OK);
    CHECK(mapped_file_atomic_overwrite("ops", 0, "ABCD", 4) == MAPPED_FILE_OK);
    CHECK(mapped_file_atomic_overwrite("ops", 2, "WXYZ", 4) == MAPPED_FILE_OK);
    CHECK(mapped_file_atomic_overwrite("ops", 6, "fail", 4) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_atomic_overwrite("ops", 12, "x", 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_atomic_overwrite("ops", UINT64_MAX, "x", 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_atomic_overwrite("ops", UINT64_MAX, nullptr, 0) == MAPPED_FILE_OK);
    MAPPED_FILE_READ("ops", atomic_result) {
        CHECK(size == 13 && memcmp(data, "ABWXYZghijklm", 13) == 0);
    } MAPPED_FILE_END();
    CHECK(atomic_result == MAPPED_FILE_OK);
    MAPPED_FILE_WRITE("ops", empty) { mapped_file_erase(0, 13); } MAPPED_FILE_END();
    CHECK(empty == MAPPED_FILE_OK);
    MAPPED_FILE_READ(alias, last) { CHECK(size == 0 && data == nullptr); } MAPPED_FILE_END();
    CHECK(last == MAPPED_FILE_OK);
    if (strcmp(alias, "./ops") != 0) CHECK(unlink(alias) == 0);
    CHECK(unlink("ops") == 0);
}

static void eviction(void)
{
    char key[24];
    for (int i = 0; i < 32; ++i) {
        snprintf(key, sizeof key, "cache-%d", i);
        make_file(key, 1);
        MAPPED_FILE_READ(key, f) { CHECK(size == 1); } MAPPED_FILE_END();
        CHECK(f == MAPPED_FILE_OK);
    }
    for (int i = 0; i < 32; ++i) {
        snprintf(key, sizeof key, "cache-%d", i);
        MAPPED_FILE_READ(key, f) { CHECK(size == 1); } MAPPED_FILE_END();
        CHECK(f == MAPPED_FILE_OK);
    }
    make_file("extra", 1);
    MAPPED_FILE_READ("extra", extra) { CHECK(size == 1); } MAPPED_FILE_END();
    CHECK(extra == MAPPED_FILE_OK && unlink("extra") == 0);
    for (int i = 0; i < 32; ++i) {
        snprintf(key, sizeof key, "cache-%d", i);
        CHECK(unlink(key) == 0);
    }
    bool ran = false;
    MAPPED_FILE_READ("cache-1", retained) { ran = true; } MAPPED_FILE_END();
    CHECK(ran && retained == MAPPED_FILE_IO_ERROR && errno == ENOENT);
    MAPPED_FILE_READ("cache-0", missing) { abort(); } MAPPED_FILE_END();
    CHECK(missing == MAPPED_FILE_IO_ERROR && errno == ENOENT);
}

int main(void)
{
    alarm(30);
    long p = sysconf(_SC_PAGESIZE);
    CHECK(p > 0);
    page = (size_t)p;
    char dir[48];
    snprintf(dir, sizeof dir, "mapped-pool-test-%ld", (long)getpid());
    CHECK(mkdir(dir, 0700) == 0 && chdir(dir) == 0);
    checkpoint_capacity();
    puts("PASS 32 idle checkpoint owners, exhaustion and reuse after thread exit");
    concurrency();
    queued_writer_failure();
    puts("PASS shared readers, exclusive alias writers, concurrent writes on different files");
    scope_and_faults();
    puts("PASS early return, same-thread nesting, real read/write SIGBUS, retirement with a live borrower");
    retry_faults();
    puts("PASS real SIGBUS retry, exhaustion, pre-edit replay and dirty-write suppression");
    validation();
    puts("PASS mtime, stale writer rejection, own-write baseline, rename, resize and unlink");
    edits();
    puts("PASS chained edits, alias size refresh, sticky errors and atomic overwrite windows");
    eviction();
    CHECK(chdir("..") == 0 && rmdir(dir) == 0);
    puts("PASS 32 cached paths, LRU eviction, native open error");
}
