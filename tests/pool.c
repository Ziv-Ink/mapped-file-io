#include "../mapped_file_io.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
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
    int ready_fd, release_fd, finish_fd;
} slot_gate;

static void *hold_checkpoint(void *arg)
{
    const slot_gate *gate = arg;
    char token;
    mapped_file_status scope_status;
    MAPPED_FILE_READ("slots", data, size, 0, scope_status) {
        CHECK(size == 1);
        CHECK(write(gate->ready_fd, "r", 1) == 1);
        CHECK(read(gate->release_fd, &token, 1) == 1);
    } ON_ERROR {
        abort();
    }
    // Remain alive after releasing the checkpoint.
    CHECK(read(gate->finish_fd, &token, 1) == 1);
    return nullptr;
}

static void checkpoint_capacity(void)
{
    enum { capacity = 128 };
    make_file("slots", 1);
    int ready[2], release[2], finish[2];
    CHECK(pipe(ready) == 0 && pipe(release) == 0 && pipe(finish) == 0);
    slot_gate gate = {ready[1], release[0], finish[0]};
    pthread_t threads[capacity + 1];
    char token;
    for (size_t i = 0; i < capacity; ++i) {
        CHECK(pthread_create(&threads[i], nullptr, hold_checkpoint, &gate) == 0);
        CHECK(read(ready[0], &token, 1) == 1);
    }
    CHECK(pthread_create(&threads[capacity], nullptr, hold_checkpoint, &gate) == 0);
    struct pollfd waiter = {.fd = ready[0], .events = POLLIN};
    CHECK(poll(&waiter, 1, 100) == 0);
#ifndef __ANDROID__
    void *result;
    CHECK(pthread_cancel(threads[capacity]) == 0);
    CHECK(pthread_join(threads[capacity], &result) == 0 && result == PTHREAD_CANCELED);
    CHECK(pthread_create(&threads[capacity], nullptr, hold_checkpoint, &gate) == 0);
#endif
    CHECK(write(release[1], "x", 1) == 1);
    CHECK(poll(&waiter, 1, 5000) == 1 && read(ready[0], &token, 1) == 1);
    for (size_t i = 0; i < capacity; ++i) CHECK(write(release[1], "x", 1) == 1);
    for (size_t i = 0; i <= capacity; ++i) CHECK(write(finish[1], "x", 1) == 1);
    for (size_t i = 0; i <= capacity; ++i) CHECK(pthread_join(threads[i], nullptr) == 0);
#ifndef __ANDROID__
    // Cancel inside an admitted body, then verify the writer can still enter.
    pthread_t admitted;
    CHECK(pthread_create(&admitted, nullptr, hold_checkpoint, &gate) == 0);
    CHECK(read(ready[0], &token, 1) == 1);
    CHECK(pthread_cancel(admitted) == 0);
    CHECK(pthread_join(admitted, &result) == 0 && result == PTHREAD_CANCELED);
#endif
    for (size_t i = 0; i < 2; ++i) {
        CHECK(close(ready[i]) == 0 && close(release[i]) == 0 && close(finish[i]) == 0);
    }
    mapped_file_status scope_status;
    MAPPED_FILE_WRITE("slots", data, size, 0, scope_status) { CHECK(size == 1); } ON_ERROR { abort(); }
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
        mapped_file_status f = MAPPED_FILE_OK;
        MAPPED_FILE_WRITE(j->path, file_bytes, file_size, 0, f) { hold(j); mapped_file_overwrite(0, &j->value, 1); } ON_ERROR {}
        CHECK(f == j->expected);
    } else {
        mapped_file_status f = MAPPED_FILE_OK;
        MAPPED_FILE_READ(j->path, data, size, 0, f) { hold(j); CHECK(size > 0); j->value = data[0]; } ON_ERROR {}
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

static void backup_admission(void)
{
    job reader = {.path = "copy"};
    job writer = {.path = "copy", .write = true, .value = 42};
    make_file("backed", page);
    mapped_file_status backed = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("backed", file_bytes, file_size, 0, backed, "copy") {
        start(&reader);
        entered(&reader);
        finish(&reader);
        start(&writer);
        expect_blocked(&writer);
        CHECK(mapped_file_overwrite(0, "x", 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(backed == MAPPED_FILE_OK);
    entered(&writer);
    finish(&writer);
    CHECK(unlink("copy") == 0);

    volatile unsigned attempts = 0;
    mapped_file_status retried = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("backed", file_bytes, file_size, 1, retried, "other-copy") {
        ++attempts;
        CHECK(truncate("backed", 0) == 0);
        (void)((const volatile uint8_t *)file_bytes)[0];
        abort();
    } ON_ERROR {}
    CHECK(retried == MAPPED_FILE_CHANGED && attempts == 1);
    mapped_file_status intact = MAPPED_FILE_OK;
    MAPPED_FILE_READ("other-copy", data, size, 0, intact) { CHECK(size == page && data[0] == 'x'); } ON_ERROR {}
    CHECK(intact == MAPPED_FILE_OK && unlink("backed") == 0 && unlink("other-copy") == 0);
}

typedef struct {
    atomic_uint ready, entered;
    atomic_bool start, declined;
} backup_race_gate;

typedef struct {
    backup_race_gate *gate;
    const char *source, *backup;
    char replacement;
    mapped_file_status status;
    int error;
} backup_racer;

static void *race_backup(void *arg)
{
    backup_racer *racer = arg;
    backup_race_gate *gate = racer->gate;
    atomic_fetch_add(&gate->ready, 1);
    while (!atomic_load(&gate->start)) sched_yield();
    mapped_file_status status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(racer->source, file_bytes, file_size, 0, status, racer->backup) {
        CHECK(atomic_fetch_add(&gate->entered, 1) == 0);
        // Keep the winning write scope open until the loser returns.
        while (!atomic_load(&gate->declined)) sched_yield();
        CHECK(mapped_file_overwrite(0, &racer->replacement, 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    racer->error = errno;
    racer->status = status;
    if (status != MAPPED_FILE_OK) atomic_store(&gate->declined, true);
    return nullptr;
}

static void check_race_bytes(const char *path, const char *expected)
{
    FILE *f = fopen(path, "rb");
    CHECK(f);
    char bytes[8];
    size_t length = strlen(expected);
    CHECK(length <= sizeof bytes && fread(bytes, 1, sizeof bytes, f) == length);
    CHECK(memcmp(bytes, expected, length) == 0 && fgetc(f) == EOF && !ferror(f));
    CHECK(fclose(f) == 0);
}

static void backup_race(void)
{
    for (unsigned trial = 0; trial < 16; ++trial) {
        char first[32], second[32], backup[32];
        snprintf(first, sizeof first, "race-first-%u", trial);
        snprintf(second, sizeof second, "race-second-%u", trial);
        snprintf(backup, sizeof backup, "race-backup-%u", trial);
        FILE *f = fopen(first, "wbx");
        CHECK(f && fputs("abc", f) >= 0 && fclose(f) == 0);
        f = fopen(second, "wbx");
        CHECK(f && fputs("defghi", f) >= 0 && fclose(f) == 0);

        backup_race_gate gate = {};
        backup_racer a = {&gate, first, backup, 'A', MAPPED_FILE_UNAVAILABLE, 0};
        backup_racer b = {&gate, second, backup, 'D', MAPPED_FILE_UNAVAILABLE, 0};
        pthread_t one, two;
        CHECK(pthread_create(&one, nullptr, race_backup, &a) == 0);
        CHECK(pthread_create(&two, nullptr, race_backup, &b) == 0);
        while (atomic_load(&gate.ready) != 2) sched_yield();
        atomic_store(&gate.start, true);
        CHECK(pthread_join(one, nullptr) == 0 && pthread_join(two, nullptr) == 0);

        CHECK((a.status == MAPPED_FILE_OK) != (b.status == MAPPED_FILE_OK));
        CHECK(atomic_load(&gate.entered) == 1);
        bool first_won = a.status == MAPPED_FILE_OK;
        const backup_racer *loser = first_won ? &b : &a;
        CHECK(loser->status == MAPPED_FILE_IO_ERROR && loser->error == EEXIST);
        check_race_bytes(first, first_won ? "Abc" : "abc");
        check_race_bytes(second, first_won ? "defghi" : "Defghi");
        check_race_bytes(backup, first_won ? "abc" : "defghi");
        CHECK(unlink(first) == 0 && unlink(second) == 0 && unlink(backup) == 0);
    }
    puts("PASS 16 backup races, with one winner and an unchanged losing original");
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
    mapped_file_status f = MAPPED_FILE_OK;
    MAPPED_FILE_READ("a", data, size, 0, f) { CHECK(data[0] == 2); } ON_ERROR {}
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

static void finish_write(void)
{
    mapped_file_status f = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("edit", file_bytes, file_size, 0, f) { mapped_file_overwrite(0, (uint8_t[]){7}, 1); break; } ON_ERROR {}
    CHECK(f == MAPPED_FILE_OK);
}

static void scope_and_faults(void)
{
    make_file("edit", page * 2);
    finish_write();
    mapped_file_status outer = MAPPED_FILE_OK;
    MAPPED_FILE_READ("edit", data, size, 0, outer) {
        CHECK(data[0] == 7);
        mapped_file_status inner = MAPPED_FILE_OK;
        MAPPED_FILE_WRITE("different-missing-file", file_bytes, file_size, 0, inner) { abort(); } ON_ERROR {}
        CHECK(inner == MAPPED_FILE_NESTED);
    } ON_ERROR {}
    CHECK(outer == MAPPED_FILE_OK);

    job old = {.path="edit", .expected=MAPPED_FILE_CHANGED};
    start(&old); entered(&old);
    CHECK(truncate("edit", (off_t)page) == 0);
    mapped_file_status bad = MAPPED_FILE_OK;
    MAPPED_FILE_READ("edit", data, size, 0, bad) {
        CHECK(size == page * 2);
        (void)((const volatile uint8_t *)data)[page];
        abort();
    } ON_ERROR {}
    CHECK(bad == MAPPED_FILE_FAULT);
    job waiting = {.path="edit"};
    start(&waiting);
    expect_blocked(&waiting);
    finish(&old);
    entered(&waiting);
    finish(&waiting);
    mapped_file_status fresh = MAPPED_FILE_OK;
    MAPPED_FILE_READ("edit", data, size, 0, fresh) { CHECK(size == page && data[0] == 7); } ON_ERROR {}
    CHECK(fresh == MAPPED_FILE_OK);
    mapped_file_status bad_write = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("edit", file_bytes, file_size, 0, bad_write) {
        CHECK(truncate("edit", 0) == 0);
        mapped_file_overwrite(0, (uint8_t[]){1}, 1);
        abort();
    } ON_ERROR {}
    CHECK(bad_write == MAPPED_FILE_PARTIAL_WRITE);
    mapped_file_status empty = MAPPED_FILE_OK;
    MAPPED_FILE_READ("edit", data, size, 0, empty) { CHECK(size == 0 && data == nullptr); } ON_ERROR {}
    CHECK(empty == MAPPED_FILE_OK && truncate("edit", 1) == 0);
    mapped_file_status grown = MAPPED_FILE_OK;
    MAPPED_FILE_READ("edit", data, size, 0, grown) { CHECK(size == 1); } ON_ERROR {}
    CHECK(grown == MAPPED_FILE_OK && unlink("edit") == 0);
}

static void retry_faults(void)
{
    volatile unsigned attempts = 0;
    unsigned path_calls = 0, budget_calls = 0;
    make_file("retry", 2 * page);
    mapped_file_status refreshed = MAPPED_FILE_OK;
    MAPPED_FILE_READ((++path_calls, "retry"), data, size, (++budget_calls, 1), refreshed) {
        if (++attempts == 1) {
            CHECK(size == 2 * page && truncate("retry", (off_t)page) == 0);
            (void)((const volatile uint8_t *)data)[page];
            abort();
        }
        CHECK(size == page && data[0] == 0);
    } ON_ERROR {}
    CHECK(refreshed == MAPPED_FILE_OK && attempts == 2 && path_calls == 1 && budget_calls == 1);

    CHECK(unlink("retry") == 0);
    make_file("budget", 4 * page);
    attempts = 0;
    mapped_file_status exhausted = MAPPED_FILE_OK;
    MAPPED_FILE_READ("budget", data, size, 2, exhausted) {
        ++attempts;
        CHECK(size >= page && truncate("budget", (off_t)(size - page)) == 0);
        (void)((const volatile uint8_t *)data)[size - 1];
        abort();
    } ON_ERROR {}
    CHECK(exhausted == MAPPED_FILE_FAULT && attempts == 3);

    attempts = 0;
    mapped_file_status clean = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("budget", file_bytes, file_size, 1, clean) {
        if (++attempts == 1) {
            // White-box fixture: insert stages its source before mutating the file.
            const uint8_t *source = file_bytes;
            CHECK(truncate("budget", 0) == 0);
            (void)mapped_file_insert(0, source, 1);
            abort();
        }
        CHECK(mapped_file_insert(0, "X", 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(clean == MAPPED_FILE_OK && attempts == 2);

    make_file("dirty", 2 * page);
    attempts = 0;
    mapped_file_status modified = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("dirty", file_bytes, file_size, 2, modified) {
        ++attempts;
        CHECK(mapped_file_insert(0, "A", 1) == MAPPED_FILE_OK);
        CHECK(truncate("dirty", (off_t)page) == 0);
        (void)mapped_file_overwrite(page, "B", 1);
        abort();
    } ON_ERROR {}
    CHECK(modified == MAPPED_FILE_PARTIAL_WRITE && attempts == 1);
    mapped_file_status check = MAPPED_FILE_OK;
    MAPPED_FILE_READ("dirty", data, size, 0, check) { CHECK(size == page && data[0] == 'A'); } ON_ERROR {}
    CHECK(check == MAPPED_FILE_OK);
    attempts = 0;
    mapped_file_status invalid = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("dirty", file_bytes, file_size, 3, invalid) {
        ++attempts;
        CHECK(mapped_file_erase(page, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    } ON_ERROR {}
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
    mapped_file_status before = MAPPED_FILE_OK;
    MAPPED_FILE_READ("checked", data, size, 0, before) { set_time("checked", 1600000000); } ON_ERROR {}
    CHECK(before == MAPPED_FILE_CHANGED);
    mapped_file_status baseline = MAPPED_FILE_OK;
    MAPPED_FILE_READ("checked", data, size, 0, baseline) { CHECK(size == page); } ON_ERROR {}
    CHECK(baseline == MAPPED_FILE_OK);
    set_time("checked", 1600000001);
    mapped_file_status upgrade = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("checked", file_bytes, file_size, 0, upgrade) { abort(); } ON_ERROR {}
    CHECK(upgrade == MAPPED_FILE_CHANGED); // cached read-only entry
    mapped_file_status warm = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("checked", file_bytes, file_size, 0, warm) { mapped_file_overwrite(0, (uint8_t[]){42}, 1); } ON_ERROR {}
    CHECK(warm == MAPPED_FILE_OK);
    mapped_file_status own = MAPPED_FILE_OK;
    MAPPED_FILE_READ("checked", data, size, 0, own) { CHECK(data[0] == 42); } ON_ERROR {}
    CHECK(own == MAPPED_FILE_OK);
    set_time("checked", 1600000002);
    mapped_file_status stale = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("checked", file_bytes, file_size, 0, stale) { abort(); } ON_ERROR {}
    CHECK(stale == MAPPED_FILE_CHANGED); // cached writable entry
    make_file("replacement", page);
    mapped_file_status replaced = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("checked", file_bytes, file_size, 0, replaced) {
        mapped_file_overwrite(0, (uint8_t[]){7}, 1);
        CHECK(rename("replacement", "checked") == 0);
    } ON_ERROR {}
    CHECK(replaced == MAPPED_FILE_PARTIAL_WRITE);
    mapped_file_status resize = MAPPED_FILE_OK;
    MAPPED_FILE_READ("checked", data, size, 0, resize) {
        CHECK(data[0] == 0);
        CHECK(truncate("checked", 1) == 0);
    } ON_ERROR {}
    CHECK(resize == MAPPED_FILE_CHANGED);
    mapped_file_status gone = MAPPED_FILE_OK;
    MAPPED_FILE_READ("checked", data, size, 0, gone) {
        CHECK(size == 1 && unlink("checked") == 0);
    } ON_ERROR {}
    CHECK(gone == MAPPED_FILE_IO_ERROR && errno == ENOENT);

    make_file("cached", 8);
    mapped_file_status primed = MAPPED_FILE_OK;
    MAPPED_FILE_READ("cached", data, size, 0, primed) { CHECK(size == 8); } ON_ERROR {}
    CHECK(primed == MAPPED_FILE_OK);
    make_file("new-file", 16);
    CHECK(rename("new-file", "cached") == 0);
    size_t observed = 0;
    mapped_file_status old = MAPPED_FILE_OK;
    MAPPED_FILE_READ("cached", data, size, 0, old) { observed = size; } ON_ERROR {}
    CHECK(old == MAPPED_FILE_CHANGED && observed == 8);
    mapped_file_status fresh = MAPPED_FILE_OK;
    MAPPED_FILE_READ("cached", data, size, 0, fresh) { observed = size; } ON_ERROR {}
    CHECK(fresh == MAPPED_FILE_OK && observed == 16 && unlink("cached") == 0);
}

static void edits(void)
{
    make_file("ops", 0);
    CHECK(mapped_file_insert(0, "x", 1) == MAPPED_FILE_UNAVAILABLE);
    mapped_file_status first = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("ops", file_bytes, file_size, 0, first) {
        CHECK(mapped_file_insert(0, "abcd", 4) == MAPPED_FILE_OK);
        CHECK(mapped_file_insert(2, "XYZ", 3) == MAPPED_FILE_OK);
        CHECK(mapped_file_erase(1, 2) == MAPPED_FILE_OK); // aYZcd
        CHECK(mapped_file_overwrite(1, "12", 2) == MAPPED_FILE_OK);
        CHECK(mapped_file_atomic_overwrite("ops", 0, "x", 1) == MAPPED_FILE_NESTED);
    } ON_ERROR {}
    CHECK(first == MAPPED_FILE_OK);
    mapped_file_status readback = MAPPED_FILE_OK;
    MAPPED_FILE_READ("ops", data, size, 0, readback) {
        CHECK(size == 5 && memcmp(data, "a12cd", 5) == 0);
        CHECK(mapped_file_erase(0, 1) == MAPPED_FILE_UNAVAILABLE);
    } ON_ERROR {}
    CHECK(readback == MAPPED_FILE_OK);
    CHECK(link("ops", "ops-hard") == 0 || errno == EPERM || errno == EACCES ||
          errno == EOPNOTSUPP);
    const char *alias = access("ops-hard", F_OK) == 0 ? "ops-hard" : "./ops";
    mapped_file_status before = MAPPED_FILE_OK;
    MAPPED_FILE_READ(alias, data, size, 0, before) { CHECK(size == 5); } ON_ERROR {}
    CHECK(before == MAPPED_FILE_OK);
    mapped_file_status partial = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("ops", file_bytes, file_size, 0, partial) {
        mapped_file_insert(5, "!", 1);
        CHECK(mapped_file_erase(4, SIZE_MAX) == MAPPED_FILE_INVALID_ARGUMENT);
        CHECK(mapped_file_insert(0, "oops", 4) == MAPPED_FILE_INVALID_ARGUMENT);
    } ON_ERROR {}
    CHECK(partial == MAPPED_FILE_PARTIAL_WRITE);
    mapped_file_status updated = MAPPED_FILE_OK;
    MAPPED_FILE_READ(alias, data, size, 0, updated) { CHECK(size == 6 && memcmp(data, "a12cd!", 6) == 0); } ON_ERROR {}
    CHECK(updated == MAPPED_FILE_OK);
    mapped_file_status reset = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("ops", file_bytes, file_size, 0, reset) {
        mapped_file_erase(0, 6);
        mapped_file_insert(0, "abcdefghijklm", 13);
    } ON_ERROR {}
    CHECK(reset == MAPPED_FILE_OK);
    CHECK(mapped_file_atomic_overwrite("ops", 0, "ABCD", 4) == MAPPED_FILE_OK);
    CHECK(mapped_file_atomic_overwrite("ops", 2, "WXYZ", 4) == MAPPED_FILE_OK);
    CHECK(mapped_file_atomic_overwrite("ops", 6, "fail", 4) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_atomic_overwrite("ops", 12, "x", 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_atomic_overwrite("ops", UINT64_MAX, "x", 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_atomic_overwrite("ops", UINT64_MAX, nullptr, 0) == MAPPED_FILE_OK);
    mapped_file_status atomic_result = MAPPED_FILE_OK;
    MAPPED_FILE_READ("ops", data, size, 0, atomic_result) {
        CHECK(size == 13 && memcmp(data, "ABWXYZghijklm", 13) == 0);
    } ON_ERROR {}
    CHECK(atomic_result == MAPPED_FILE_OK);
    mapped_file_status empty = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE("ops", file_bytes, file_size, 0, empty) { mapped_file_erase(0, 13); } ON_ERROR {}
    CHECK(empty == MAPPED_FILE_OK);
    mapped_file_status last = MAPPED_FILE_OK;
    MAPPED_FILE_READ(alias, data, size, 0, last) { CHECK(size == 0 && data == nullptr); } ON_ERROR {}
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
        mapped_file_status f = MAPPED_FILE_OK;
        MAPPED_FILE_READ(key, data, size, 0, f) { CHECK(size == 1); } ON_ERROR {}
        CHECK(f == MAPPED_FILE_OK);
    }
    for (int i = 0; i < 32; ++i) {
        snprintf(key, sizeof key, "cache-%d", i);
        mapped_file_status f = MAPPED_FILE_OK;
        MAPPED_FILE_READ(key, data, size, 0, f) { CHECK(size == 1); } ON_ERROR {}
        CHECK(f == MAPPED_FILE_OK);
    }
    make_file("extra", 1);
    mapped_file_status extra = MAPPED_FILE_OK;
    MAPPED_FILE_READ("extra", data, size, 0, extra) { CHECK(size == 1); } ON_ERROR {}
    CHECK(extra == MAPPED_FILE_OK && unlink("extra") == 0);
    for (int i = 0; i < 32; ++i) {
        snprintf(key, sizeof key, "cache-%d", i);
        CHECK(unlink(key) == 0);
    }
    bool ran = false;
    mapped_file_status retained = MAPPED_FILE_OK;
    MAPPED_FILE_READ("cache-1", data, size, 0, retained) { ran = true; } ON_ERROR {}
    CHECK(ran && retained == MAPPED_FILE_IO_ERROR && errno == ENOENT);
    mapped_file_status missing = MAPPED_FILE_OK;
    MAPPED_FILE_READ("cache-0", data, size, 0, missing) { abort(); } ON_ERROR {}
    CHECK(missing == MAPPED_FILE_IO_ERROR && errno == ENOENT);
}

static void pool_tests(void)
{
    checkpoint_capacity();
    puts("PASS 128 active checkpoints, capacity wait and reuse before thread exit");
#ifndef __ANDROID__
    make_file("cancel", 1);
    job writer = {.path = "./cancel", .write = true};
    mapped_file_status scope_status;
    MAPPED_FILE_READ("cancel", bytes, size, 0, scope_status) {
        start(&writer);
        expect_blocked(&writer);
        void *result;
        CHECK(pthread_cancel(writer.thread) == 0);
        CHECK(pthread_join(writer.thread, &result) == 0 && result == PTHREAD_CANCELED);
    } ON_ERROR { abort(); }
    mapped_file_status second_status;
    MAPPED_FILE_READ("cancel", bytes, size, 0, second_status) { CHECK(size == 1); } ON_ERROR { abort(); }
    CHECK(unlink("cancel") == 0);
#endif
    backup_admission();
    concurrency();
    queued_writer_failure();
    puts("PASS shared readers, exclusive alias writers, concurrent writes on different files");
    scope_and_faults();
    puts("PASS early scope finish, same-thread nesting, real read/write SIGBUS, retirement with a live borrower");
    retry_faults();
    puts("PASS real SIGBUS retry, exhaustion, pre-edit replay and dirty-write suppression");
    validation();
    puts("PASS mtime, stale writer rejection, own-write baseline, rename, resize and unlink");
    edits();
    puts("PASS chained edits, alias size refresh, sticky errors and atomic overwrite windows");
    eviction();
    puts("PASS 32 cached paths, LRU eviction, native open error");
}

int main(int argc, char **argv)
{
    alarm(30);
#ifdef __APPLE__
    if (argc == 2 && (!strcmp(argv[1], "--exec") || !strcmp(argv[1], "--after-exec"))) {
        mapped_file_status scope_status;
        MAPPED_FILE_READ(argv[0], bytes, size, 0, scope_status) { CHECK(size > 0); } ON_ERROR { abort(); }
        if (!strcmp(argv[1], "--exec")) {
            execl(argv[0], argv[0], "--after-exec", (char *)nullptr);
            abort();
        }
        return 0;
    }
#endif
    long p = sysconf(_SC_PAGESIZE);
    CHECK(p > 0);
    page = (size_t)p;
    char dir[48];
    snprintf(dir, sizeof dir, "mapped-pool-test-%ld", (long)getpid());
    CHECK(mkdir(dir, 0700) == 0 && chdir(dir) == 0);
    if (argc == 2 && strcmp(argv[1], "--backup-race") == 0)
        backup_race();
    else {
        CHECK(argc == 1);
        pool_tests();
    }
    CHECK(chdir("..") == 0 && rmdir(dir) == 0);
}
