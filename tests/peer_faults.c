// Compile into each of two independent POSIX plugin images. The host passes
// a unique absolute prefix in a disposable directory. No shared C objects.
#include "mapped_file_io.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *lock_path;
#define REQUIRE(expr) do { if (!(expr)) { \
    fprintf(stderr, "pair %d line %d: %s errno=%d\n", round_number, __LINE__, #expr, errno); \
    return __LINE__; } } while (0)

static char names[13][PATH_MAX];
enum { data, copy, ready, entered, read_wait, write_wait, read_done, write_done,
       restored, committed, verified, finished, other_data };
static int round_number;
static bool interrupt_edit, hold_cleanup, cleanup_ok;
static volatile bool cut_ok; // Observed after the callback can be abandoned.
static struct sigaction prior_action;

static bool marked(int index) { return !access(names[index], F_OK); }
static bool mark(int index)
{
    int fd = open(names[index], O_CREAT | O_EXCL | O_WRONLY, 0600);
    return fd >= 0 && !close(fd);
}

static bool await_mark(int index)
{
    for (int i = 0; i < 10000; ++i) {
        if (marked(index)) return true;
        usleep(2000);
    }
    return false;
}

static bool matches(int index, uint8_t first)
{
    int fd = open(names[index], O_RDONLY);
    if (fd < 0) return false;
    uint8_t bytes[4096];
    struct stat st;
    bool ok = !fstat(fd, &st) && st.st_size == 4096 &&
              read(fd, bytes, sizeof bytes) == 4096 && bytes[0] == first;
    for (size_t i = 1; ok && i < sizeof bytes; ++i) ok = bytes[i] == 'A';
    return !close(fd) && ok;
}

static bool seed_file(int index)
{
    uint8_t bytes[4096];
    memset(bytes, 'A', sizeof bytes);
    int fd = open(names[index], O_CREAT | O_EXCL | O_WRONLY, 0600);
    return fd >= 0 && write(fd, bytes, sizeof bytes) == 4096 && !close(fd);
}

static bool cut_source(void)
{
    if (!matches(copy, round_number == 1 ? 'A' : 'Z') || !mark(entered) ||
        !await_mark(read_wait) || !await_mark(write_wait)) return false;
    usleep(50000);
    return !marked(read_done) && !marked(write_done) && matches(data, 'A') &&
           !truncate(names[data], 0);
}

static bool check_cleanup_lock(void)
{
    struct sigaction current;
    if (sigaction(SIGBUS, nullptr, &current) ||
        current.sa_handler != prior_action.sa_handler) return false;
    int fd = open(lock_path, O_RDWR);
    if (fd < 0) return false;
    bool blocked = flock(fd, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK;
    if (close(fd) || !blocked || !matches(copy, 'Z') || !mark(entered) ||
        !await_mark(write_wait)) return false;
    usleep(50000);
    return !marked(write_done);
}

#ifdef MFIO_JNI
unsigned mfio_test_read_maps;
const char *mfio_test_interrupt_source;
#endif
bool mapped_file_test_fail(const char *point, size_t offset, size_t length)
{
#ifdef MFIO_JNI
    if (!strcmp(point, "read_map")) ++mfio_test_read_maps;
    if (mfio_test_interrupt_source && !strcmp(point, "editing")) {
        if (truncate(mfio_test_interrupt_source, 0)) return true;
        mfio_test_interrupt_source = nullptr;
    }
#endif
    (void)offset;
    (void)length;
    if (interrupt_edit && !strcmp(point, "editing")) {
        interrupt_edit = false;
        cut_ok = cut_source();
    }
    if (hold_cleanup && !strcmp(point, "unlock")) cleanup_ok = check_cleanup_lock();
    return false;
}

static mapped_file_status trigger(const uint8_t *p, size_t n)
{
    if (n != 4096) return MAPPED_FILE_INVALID_ARGUMENT;
    cut_ok = cut_source();
    if (cut_ok) (void)*(const volatile uint8_t *)p;
    return MAPPED_FILE_IO_ERROR;
}
MAPPED_READ_DEFINE_CALLBACK(trigger);

static mapped_file_status read_empty(const uint8_t *p, size_t n)
{
    return !p && !n ? MAPPED_FILE_OK : MAPPED_FILE_IO_ERROR;
}
MAPPED_READ_DEFINE_CALLBACK(read_empty);

typedef struct {
    mapped_file *file;
    mapped_read_batch *reads;
    mapped_edit_batch *edits;
    mapped_file_status status;
} waiter;

static void *request(void *arg)
{
    waiter *w = arg;
    if (!mark(w->reads ? read_wait : write_wait)) return arg;
    w->status = w->reads ? mapped_file_execute_read_batch(w->file, w->reads, 0, 2) : mapped_file_execute_edit_batch(w->file, w->edits);
    if (!mark(w->reads ? read_done : write_done)) return arg;
    return nullptr;
}

static int exercise_round(bool owner)
{
    if (owner) {
        REQUIRE(seed_file(data));
        REQUIRE(mark(ready));
    } else REQUIRE(await_mark(ready));
    mapped_file *f;
    mapped_read_batch b = {0};
    mapped_edit_batch e = {0};
    REQUIRE(!mapped_file_open(&f, names[data], names[copy]));
    REQUIRE(!mapped_edit_batch_add_overwrite(&e, 0, "Z", 1));
    if (owner) {
        REQUIRE(await_mark(verified));
        cut_ok = false;
        if (round_number == 1) {
            REQUIRE(seed_file(copy)); // Occupied backup must neither block nor be touched by the read.
            REQUIRE(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, trigger));
            REQUIRE(mapped_file_execute_read_batch(f, &b, 0, 2) == MAPPED_FILE_CHANGED);
        } else {
            interrupt_edit = true;
            REQUIRE(mapped_file_execute_edit_batch(f, &e) == MAPPED_FILE_WRITE_UNCONFIRMED);
        }
        REQUIRE(cut_ok && await_mark(read_done) && await_mark(write_done));
        struct stat st;
        REQUIRE(!stat(names[data], &st) && !st.st_size && matches(copy, round_number == 1 ? 'A' : 'Z'));
        REQUIRE(!rename(names[copy], names[data]) && !mapped_file_refresh(f));
        REQUIRE(mark(restored) && await_mark(committed));
        REQUIRE(matches(data, 'Z') && !marked(copy));
        REQUIRE(!mapped_file_refresh(f));
        REQUIRE(await_mark(finished));
        for (int i = 0; i <= finished; ++i) if (i != copy) REQUIRE(!unlink(names[i]));
    } else {
        mapped_file *other;
        REQUIRE(!mapped_file_open(&other, names[data], names[copy]));
        REQUIRE(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, read_empty));
        REQUIRE(mark(verified) && await_mark(entered));
        waiter r = {.file = f, .reads = &b}, w = {.file = other, .edits = &e};
        pthread_t reader, writer;
        REQUIRE(!pthread_create(&reader, nullptr, request, &r));
        REQUIRE(!pthread_create(&writer, nullptr, request, &w));
        void *result;
        REQUIRE(!pthread_join(reader, &result) && !result);
        REQUIRE(!pthread_join(writer, &result) && !result);
        // The first failed operation cannot refresh the second object.
        REQUIRE(r.status == MAPPED_FILE_OK && w.status == MAPPED_FILE_CHANGED);
        REQUIRE(await_mark(restored) && !mapped_file_refresh(other));
        REQUIRE(!mapped_edit_batch_add_overwrite(&e, 0, "Z", 1));
        REQUIRE(!mapped_file_execute_edit_batch(other, &e));
        REQUIRE(!mapped_file_close(other, true) && mark(committed));
        REQUIRE(mark(finished));
    }
    mapped_read_batch_free(&b);
    mapped_edit_batch_free(&e);
    mapped_file_close(f, true);
    return 0;
}

static int exercise_cleanup(bool owner)
{
    if (owner) {
        REQUIRE(seed_file(data) && seed_file(other_data) && mark(ready));
        REQUIRE(await_mark(verified));
    } else REQUIRE(await_mark(ready));
    mapped_file *f;
    mapped_edit_batch e = {0};
    REQUIRE(!mapped_file_open(&f, names[owner ? data : other_data], names[copy]));

    REQUIRE(!mapped_edit_batch_add_overwrite(&e, 0, "Z", 1));
    if (owner) {
        REQUIRE(!sigaction(SIGBUS, nullptr, &prior_action));
        hold_cleanup = true;
        REQUIRE(!mapped_file_execute_edit_batch(f, &e));
        hold_cleanup = false;
        REQUIRE(cleanup_ok && await_mark(write_done));
        REQUIRE(matches(data, 'Z') && matches(other_data, 'Z') && !marked(copy));
        REQUIRE(!unlink(names[data]) && !unlink(names[other_data]) && !unlink(names[ready]) &&
                !unlink(names[verified]) && !unlink(names[entered]) &&
                !unlink(names[write_wait]) && !unlink(names[write_done]));
    } else {
        REQUIRE(mark(verified) && await_mark(entered) && mark(write_wait));
        REQUIRE(!mapped_file_execute_edit_batch(f, &e));
        REQUIRE(!mapped_file_close(f, true) && mark(write_done));
        f = nullptr;
    }
    mapped_edit_batch_free(&e);
    REQUIRE(!mapped_file_close(f, false));
    return 0;
}

__attribute__((visibility("default"))) int run_peer(const char *prefix, bool owner, const char *guard)
{
    lock_path = guard;
    REQUIRE(!mapped_file_executor_set_lock_path(guard));
    for (round_number = 1; round_number <= 3; ++round_number) {
        for (int i = 0; i <= other_data; ++i) {
            int count = snprintf(names[i], PATH_MAX, "%s-%d-%d", prefix, round_number, i);
            REQUIRE(count > 0 && count < PATH_MAX);
        }
        int rc = round_number == 3 ? exercise_cleanup(owner) : exercise_round(owner);
        if (rc) return rc;
    }
    return 0;
}

#ifndef MFIO_JNI
__attribute__((visibility("default"))) int run_loaded(const char *prefix, bool owner, const char *guard)
{
    int rc = run_peer(prefix, owner, guard);
    REQUIRE(!mapped_file_executor_shutdown());
    return rc;
}
#endif
