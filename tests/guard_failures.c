// Interpose only in this test translation unit. Real locks, signal changes
// and mappings are used except for the exact syscall selected to fail.
#ifdef __linux__
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)
static char *guard_path;
static bool startup, retirement;
static unsigned mask_count, action_count;
static int bad_fd = -1;
static bool unlock_failure;

static int change_action(int sig, const struct sigaction *action, struct sigaction *saved)
{
    if (action && action_count && !--action_count) {
        errno = EIO;
        return -1;
    }
    return sigaction(sig, action, saved);
}

static int change_mask(int how, const sigset_t *set, sigset_t *saved)
{
    if (startup && how == SIG_UNBLOCK) return EIO;
    if (mask_count && !--mask_count) return EIO;
    return pthread_sigmask(how, set, saved);
}

static int close_checked(int fd)
{
    int result = close(fd);
    if (retirement && fd == bad_fd) {
        errno = EIO;
        return -1;
    }
    return result;
}

static pthread_mutex_t *watched;
static thread_local unsigned queue_locks;
static int count_lock(pthread_mutex_t *m)
{
    if (m == watched) ++queue_locks;
    return pthread_mutex_lock(m);
}

#define MAPPED_FILE_TEST_HOOKS
#define pthread_mutex_lock(m) count_lock(m)
#define sigaction(...) change_action(__VA_ARGS__)
#define pthread_sigmask(...) change_mask(__VA_ARGS__)
#define close(...) close_checked(__VA_ARGS__)
#include "../mapped_file_io.c"
#undef pthread_mutex_lock
#undef sigaction
#undef pthread_sigmask
#undef close

static atomic_bool contended;
static pthread_t waiter;
static bool start_waiter;
static int peer;
static unsigned invoked;

static void *wait_on_guard(void *arg)
{
    CHECK(flock(peer, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    contended = true;
    CHECK(!flock(peer, LOCK_EX));
    CHECK(!flock(peer, LOCK_UN));
    return arg;
}

bool mapped_file_test_fail(const char *point, size_t offset, size_t length)
{
    (void)offset;
    (void)length;
    if (strcmp(point, "unlock") || !unlock_failure) return false;
    if (start_waiter) {
        CHECK(!pthread_create(&waiter, nullptr, wait_on_guard, nullptr));
        while (!contended) usleep(1000);
    }
    bad_fd = signal_lock.fd;
    return true;
}

static mapped_file_status inspect_byte(const uint8_t *p, size_t n)
{
    CHECK(n == 1 && p[0] == 42);
    ++invoked;
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(inspect_byte);

static mapped_file_status record_thread(const uint8_t *p, size_t n, pthread_t *thread)
{
    CHECK(n == 1 && p[0] == 42);
    *thread = pthread_self();
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(record_thread, (pthread_t *, thread));

static void check_dispatch(mapped_file *file, size_t participants)
{
    mapped_read_batch batch = {0};
    pthread_t observed[4];
    uint64_t generations[3] = {0};
    for (size_t i = 0; i < started && i < 3; ++i) generations[i] = workers[i]->generation;
    for (size_t i = 0; i < 4; ++i)
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, record_thread, &observed[i]));
    CHECK(!mapped_file_execute_read_batch(file, &batch, 0, participants));
    CHECK(pthread_equal(observed[0], pthread_self()));
    for (size_t i = 1; i < participants; ++i)
        CHECK(pthread_equal(observed[i], workers[i - 1]->thread));
    if (participants == 1)
        for (size_t i = 1; i < 4; ++i) CHECK(pthread_equal(observed[i], pthread_self()));
    for (size_t i = 0; i < started && i < 3; ++i)
        CHECK(workers[i]->generation == generations[i] + (i + 1 < participants));
}

// Hold a scan across publication, as if a signal handler on an unrelated
// thread had paused after loading the table. The old entries must still
// be readable when the replacement becomes visible.
static void *finish_scan(void *arg)
{
    worker **snapshot = arg;
    while (atomic_load(&fault_workers) == snapshot) sched_yield();
    CHECK(snapshot[0]->index == 1 && !atomic_load(&snapshot[0]->slot.env));
    CHECK(atomic_fetch_sub(&fault_scans, 1) == 1);
    return nullptr;
}

static pthread_t hold_scan(void)
{
    pthread_t reader;
    CHECK(atomic_fetch_add(&fault_scans, 1) == 0);
    worker **snapshot = atomic_load(&fault_workers);
    CHECK(snapshot && snapshot[0]);
    CHECK(!pthread_create(&reader, nullptr, finish_scan, snapshot));
    return reader;
}

static void serial_reads(mapped_file *file)
{
    mapped_read_batch batch = {.reuse = true};
    pthread_t observed = (pthread_t)0;
    for (size_t count = 1; count <= 4096; count *= 64) {
        for (size_t i = 0; i < count; ++i)
            CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, record_thread, &observed));
        queue_locks = 0;
        CHECK(!mapped_file_execute_read_batch(file, &batch, 0, count == 1 ? SIZE_MAX : 1));
        // finish() may take the queue mutex once, regardless of job count.
        CHECK(queue_locks <= 1 && pthread_equal(observed, pthread_self()));
    }
    mapped_read_batch_free(&batch);
}

static void parallel_reads(mapped_file *file)
{
    CHECK(read_chunk_size(4, 4) == 1);
    CHECK(read_chunk_size(64, 4) == 2);
    CHECK(read_chunk_size(256, 4) == 8);
    CHECK(read_chunk_size(2048, 4) == maximum_read_chunk_jobs);
    CHECK(read_chunk_size(SIZE_MAX, 4) == maximum_read_chunk_jobs);

    mapped_read_batch batch = {0};
    pthread_t observed[4099];
    for (size_t i = 0; i < sizeof observed / sizeof *observed; ++i)
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, record_thread, &observed[i]));
    queue_locks = 0;
    CHECK(!mapped_file_execute_read_batch(file, &batch, 0, 4));
    // A warm caller takes the queue mutex for dispatch and completion only.
    CHECK(queue_locks <= 2);
    for (size_t i = 4; i < sizeof observed / sizeof *observed; ++i) {
        size_t first = i - (i - 4) % maximum_read_chunk_jobs;
        CHECK(pthread_equal(observed[first], observed[i]));
    }
}

static mapped_file_status examine(mapped_file *file, size_t retries, size_t participants)
{
    mapped_read_batch batch = {0};
    for (size_t i = 0; i < participants; ++i)
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, inspect_byte));
    mapped_file_status status = mapped_file_execute_read_batch(file, &batch, retries, participants);
    CHECK(!batch.private_arena && !batch.private_status);
    return status;
}

static void check_removed_source(void)
{
    char source[] = "removed-XXXXXX";
    int fd = mkstemp(source);
    CHECK(fd >= 0 && write(fd, "*", 1) == 1 && !close(fd));
    char *directory = realpath(".", nullptr);
    char guard[512];
    CHECK(directory && snprintf(guard, sizeof guard, "%s/./%s", directory, source) < (int)sizeof guard);
    free(directory);
    mapped_file *file;
    CHECK(!mapped_file_executor_set_lock_path(guard));
    CHECK(!mapped_file_open(&file, source, "mfio-unused.bak") && !unlink(source));
    CHECK(examine(file, 0, 1) == MAPPED_FILE_REPLACED);
    CHECK(access(source, F_OK) == -1 && errno == ENOENT);
    CHECK(access(guard, F_OK) == -1 && errno == ENOENT);
    CHECK(examine(file, 0, 1) == MAPPED_FILE_INVALID_STATE);
    mapped_file_close(file, true);
    CHECK(!mapped_file_executor_shutdown());
}

static void check_backup_collision(const char *source)
{
    char name[] = "backup-guard-XXXXXX", backup[sizeof name + sizeof "./"];
    int fd = mkstemp(name);
    CHECK(fd >= 0 && !close(fd));
    char *guard = realpath(name, nullptr);
    CHECK(guard && !unlink(name));
    CHECK(snprintf(backup, sizeof backup, "./%s", name) > 0);
    mapped_file *file;
    mapped_edit_batch edits = {0};
    CHECK(!mapped_file_executor_set_lock_path(guard));
    CHECK(!mapped_file_open(&file, source, backup));
    CHECK(!mapped_edit_batch_add_insert(&edits, 0, "*", 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_BACKUP_FAILED);
    CHECK(access(name, F_OK) == -1 && errno == ENOENT);
    CHECK(access(backup, F_OK) == -1 && errno == ENOENT);
    mapped_file_close(file, true);
    CHECK(!mapped_file_executor_shutdown());
    free(guard);
}

static mapped_file_status probe_guard(const uint8_t *data, size_t size)
{
    CHECK(size == 4 && !memcmp(data, "test", 4));
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(probe_guard);

static void check_removed_source_with_backup_collision(bool warm)
{
    char source[] = "removed-backup-XXXXXX", moved[sizeof source + sizeof ".moved"];
    char name[] = "reserved-backup-XXXXXX";
    int fd = mkstemp(source);
    CHECK(fd >= 0 && write(fd, "test", 4) == 4 && !close(fd));
    fd = mkstemp(name);
    CHECK(fd >= 0 && !close(fd));
    char *guard = realpath(name, nullptr);
    CHECK(guard && !unlink(name));
    CHECK(snprintf(moved, sizeof moved, "%s.moved", source) > 0);
    mapped_file *file;
    mapped_edit_batch edits = {0};
    CHECK(!mapped_file_executor_set_lock_path(guard));
    CHECK(!mapped_file_open(&file, source, name));
    if (warm) {
        mapped_read_batch reads = {0};
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&reads, probe_guard));
        CHECK(!mapped_file_execute_read_batch(file, &reads, 0, 1));
    }
    CHECK(!rename(source, moved));
    CHECK(!mapped_edit_batch_add_overwrite(&edits, 0, "Z", 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_REPLACED);
    CHECK(!edits.private_arena && !edits.private_status);
    CHECK(access(source, F_OK) == -1 && errno == ENOENT);
    if (warm) {
        struct stat st;
        CHECK(!stat(name, &st) && !st.st_size);
    } else CHECK(access(name, F_OK) == -1 && errno == ENOENT);
    CHECK(!rename(moved, source));
    CHECK(mapped_file_execute_atomic_overwrite(file, 0, "Z", 1) == MAPPED_FILE_INVALID_STATE);
    CHECK(!mapped_file_refresh(file));
    CHECK(mapped_file_execute_atomic_overwrite(file, 0, "Z", 1) == MAPPED_FILE_BACKUP_FAILED);
    CHECK(!mapped_edit_batch_add_overwrite(&edits, 0, "T", 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_BACKUP_FAILED && errno == EEXIST);
    fd = open(source, O_RDONLY);
    char result[4];
    CHECK(fd >= 0 && read(fd, result, sizeof result) == 4 && !memcmp(result, "test", 4) && !close(fd));
    mapped_file_close(file, true);
    CHECK(!mapped_file_executor_shutdown() && !unlink(source));
    if (warm) CHECK(!unlink(name));
    free(guard);
}

static void lifecycle(mapped_file *file, const char *data, const char *name)
{
    mapped_read_batch reads = {0};
    mapped_edit_batch edits = {0};
    mapped_file *alias;
    CHECK(!mapped_file_execute_read_batch(file, &reads, 0, 128) && !started && signal_lock.fd == -1);
    CHECK(!mapped_file_execute_edit_batch(file, &edits) && !started && signal_lock.fd == -1);
    CHECK(examine(file, 0, 1) == MAPPED_FILE_INVALID_STATE);
    CHECK(mapped_file_executor_set_lock_path("relative") == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_executor_set_lock_path(nullptr) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(!started && !invoked);

    check_removed_source();
    check_backup_collision(data);
    check_removed_source_with_backup_collision(false);
    check_removed_source_with_backup_collision(true);
    CHECK(!mapped_file_executor_set_lock_path(guard_path));
    CHECK(!mapped_file_executor_set_lock_path(guard_path));
    CHECK(mapped_file_executor_set_single_instance() == MAPPED_FILE_INVALID_STATE);
#ifdef __ANDROID__
    CHECK(!symlink(name, "guard-alias"));
#else
    CHECK(!link(name, "guard-alias"));
#endif
    CHECK(!mapped_file_open(&alias, "guard-alias", "mfio-unused.bak"));
    CHECK(examine(alias, 0, 4) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(!mapped_edit_batch_add_insert(&edits, 0, "*", 1));
    CHECK(mapped_file_execute_edit_batch(alias, &edits) == MAPPED_FILE_INVALID_ARGUMENT);
    mapped_file_close(alias, true);
    CHECK(!unlink("guard-alias"));
    struct stat st;
    CHECK(!stat(name, &st) && !st.st_size);
    CHECK(!started && !invoked);

    startup = true;
    CHECK(examine(file, 0, 3) == MAPPED_FILE_IO_ERROR);
    startup = false;
    CHECK(!started && !ready && !invoked);
    CHECK(!mapped_edit_batch_add_overwrite(&edits, 0, "*", 1));
    CHECK(!mapped_file_execute_edit_batch(file, &edits) && !started);
    int original = signal_lock.fd;
    CHECK(original >= 0);
    CHECK(!examine(file, 0, 1) && !started);
    serial_reads(file);
    CHECK(!workers && !started);
    check_dispatch(file, 2);
    pthread_t reader = hold_scan();
    check_dispatch(file, 4);
    CHECK(!pthread_join(reader, nullptr));
    CHECK(started == 3);
    serial_reads(file);
    parallel_reads(file);
    worker_handle retained_workers[] = {workers[0]->thread, workers[1]->thread, workers[2]->thread};
    check_dispatch(file, 1);
    CHECK(started == 3 && signal_lock.fd == original);

    char second[] = "guard-alt-XXXXXX";
    int fd = mkstemp(second);
    CHECK(fd >= 0 && !close(fd));
    char *alternate = realpath(second, nullptr);
    CHECK(alternate && !unlink(second));
    CHECK(mapped_file_executor_set_lock_path(alternate) == MAPPED_FILE_INVALID_STATE);
    startup = true;
    CHECK(examine(file, 0, 6) == MAPPED_FILE_IO_ERROR);
    startup = false;
    CHECK(started == 3 && ready == 3);
    CHECK(signal_lock.fd == original && !strcmp(signal_lock.path, guard_path));
    check_dispatch(file, 4);
    for (size_t i = 0; i < 3; ++i) CHECK(pthread_equal(retained_workers[i], workers[i]->thread));
    reader = hold_scan();
    CHECK(!mapped_file_executor_shutdown() && !started && !ready && signal_lock.fd == -1);
    CHECK(!pthread_join(reader, nullptr));
    CHECK(!workers && !atomic_load(&fault_workers) && !atomic_load(&fault_scans));
    CHECK(fcntl(original, F_GETFD) == -1 && errno == EBADF);
    CHECK(examine(file, 0, 1) == MAPPED_FILE_INVALID_STATE);
    CHECK(!mapped_file_executor_set_single_instance());
    CHECK(!mapped_file_executor_set_single_instance());
    CHECK(mapped_file_executor_set_lock_path(alternate) == MAPPED_FILE_INVALID_STATE);
    check_dispatch(file, 2);
    CHECK(signal_lock.fd == -1 && access(second, F_OK) == -1 && errno == ENOENT);
    CHECK(!mapped_file_executor_shutdown());
    CHECK(!mapped_file_executor_set_lock_path(alternate));
    CHECK(!examine(file, 0, 1) && invoked == 2);
    CHECK(!stat(second, &st) && !st.st_size);
    CHECK(!mapped_file_executor_shutdown());
    CHECK(!unlink(second));
    free(alternate);
}

int main(int argc, char **argv)
{
    watched = &queue;
    CHECK(argc == 2);
    char name[] = "guard-XXXXXX", data[] = "source-XXXXXX";
    peer = mkstemp(name);
    int source_fd = mkstemp(data);
    CHECK(peer >= 0 && source_fd >= 0 && write(source_fd, "*", 1) == 1 && !close(source_fd));
    guard_path = realpath(name, nullptr);
    CHECK(guard_path);
    struct sigaction prior, after;
    CHECK(!sigaction(SIGBUS, nullptr, &prior));
    mapped_file *file;
    char saved[sizeof data + sizeof ".bak"];
    snprintf(saved, sizeof saved, "%s.bak", data);
    bool restore = !strcmp(argv[1], "restore");
    bool restore_write = !strcmp(argv[1], "restore_write");
    CHECK(!mapped_file_open(&file, data, saved));

    if (!strcmp(argv[1], "executor")) {
        lifecycle(file, data, name);
        mapped_file_close(file, true);
        CHECK(!mapped_file_executor_shutdown() && !close(peer) && !unlink(name) && !unlink(data));
        free(guard_path);
        puts("PASS automatic executor lifecycle");
        return 0;
    }
    CHECK(!mapped_file_executor_set_lock_path(guard_path));

    action_count = 1;
    CHECK(examine(file, 3, 1) == MAPPED_FILE_GUARD_FAILED && !invoked);
    mapped_file *reserved;
    CHECK(mapped_file_open(&reserved, guard_path, "mfio-unused.bak") == MAPPED_FILE_INVALID_ARGUMENT);
    mask_count = 2; // Entry mask check succeeds, arming the caller fails.
    CHECK(examine(file, 3, 1) == MAPPED_FILE_GUARD_FAILED && !invoked);
    CHECK(!sigaction(SIGBUS, nullptr, &after) && after.sa_handler == prior.sa_handler);

    CHECK(access(saved, F_OK) == -1 && errno == ENOENT);
    if (!strcmp(argv[1], "retry")) {
        start_waiter = unlock_failure = true;
        CHECK(examine(file, 3, 1) == MAPPED_FILE_IO_ERROR && invoked == 1);
        CHECK(!pthread_join(waiter, nullptr) && signal_lock.fd == -1);
        start_waiter = unlock_failure = false;
        CHECK(!examine(file, 0, 1) && invoked == 2);
        struct stat a, b;
        CHECK(!fstat(peer, &a) && !fstat(signal_lock.fd, &b) && a.st_ino == b.st_ino && a.st_dev == b.st_dev);
        // Simulate a host removing and then replacing this private test lock.
        CHECK(!unlink(name));
        CHECK(examine(file, 3, 1) == MAPPED_FILE_IO_ERROR && invoked == 2);
        int replacement = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        CHECK(replacement >= 0 && !close(replacement));
        CHECK(examine(file, 3, 1) == MAPPED_FILE_IO_ERROR && invoked == 2);
    } else if (restore_write) {
        mapped_edit_batch edits = {0};

        CHECK(!mapped_edit_batch_add_insert(&edits, 0, "x", 1));
        action_count = 2;
        CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED);
        CHECK(errno == EIO && !access(saved, F_OK));
        CHECK(file->staging.failed && !file->staging.view.bytes && !file->staging.view.mapped_size);
        CHECK(flock(peer, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
        int fd = open(data, O_RDONLY);
        char result[3];
        CHECK(fd >= 0 && read(fd, result, sizeof result) == 2 && !memcmp(result, "x*", 2) && !close(fd));
        CHECK(!sigaction(SIGBUS, &prior, nullptr)); // Test host teardown only.
        mapped_edit_batch_free(&edits);
    } else if (restore) {
        action_count = 2;
        CHECK(examine(file, 3, 1) == MAPPED_FILE_GUARD_FAILED && invoked == 1);
        CHECK(flock(peer, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
        CHECK(!sigaction(SIGBUS, &prior, nullptr)); // Test host teardown only.
    } else {
        CHECK(!strcmp(argv[1], "retire"));
        retirement = unlock_failure = true;
        CHECK(examine(file, 3, 1) == MAPPED_FILE_GUARD_FAILED && invoked == 1);
    }
    bool fatal = strcmp(argv[1], "retry") != 0;
    if (fatal) {
        mapped_read_batch r = {0};
        mapped_edit_batch e = {0};


        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&r, inspect_byte));
        CHECK(!mapped_edit_batch_add_overwrite(&e, 0, "!", 1));
        CHECK(mapped_file_execute_read_batch(file, &r, 3, 1) == MAPPED_FILE_INVALID_STATE);
        CHECK(mapped_file_execute_edit_batch(file, &e) == MAPPED_FILE_INVALID_STATE);
        mapped_read_batch_free(&r);
        mapped_edit_batch_free(&e);
    }
    mapped_file_close(file, true);
    CHECK(mapped_file_executor_shutdown() == (fatal ? MAPPED_FILE_INVALID_STATE : MAPPED_FILE_OK));
    if (restore_write) CHECK(!unlink(saved));
    else CHECK(access(saved, F_OK) == -1 && errno == ENOENT);
    if (signal_lock.fd >= 0) CHECK(!close(signal_lock.fd));
    CHECK(!close(peer) && !unlink(name) && !unlink(data));
    free(guard_path);
    puts("PASS signal guard failure handling");
}
