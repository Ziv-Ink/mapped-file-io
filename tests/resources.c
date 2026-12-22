// Inject failures only in this translation unit. Every successful operation
// still uses the system allocator, file locks and memory mappings.
#ifdef __linux__
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#else
#define _DARWIN_C_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)
static const char *test_lock_path;

static unsigned countdown;
static bool fail_allocation(void)
{
    if (!countdown || --countdown) return false;
    errno = ENOMEM;
    return true;
}

static void *checked_malloc(size_t bytes)
{
    return fail_allocation() ? nullptr : malloc(bytes);
}

static void *checked_calloc(size_t count, size_t bytes)
{
    return fail_allocation() ? nullptr : calloc(count, bytes);
}

static char *checked_strdup(const char *value)
{
    return fail_allocation() ? nullptr : strdup(value);
}

static bool fail_getcwd, fail_stat, fail_fstat;
static char *checked_getcwd(char *buffer, size_t size)
{
    if (!fail_getcwd) return getcwd(buffer, size);
    errno = 0;
    return nullptr;
}

static int checked_stat(const char *path, struct stat *info)
{
    if (!fail_stat) return stat(path, info);
    errno = 0;
    return -1;
}

static int checked_fstat(int fd, struct stat *info)
{
    if (!fail_fstat) return fstat(fd, info);
    errno = 0;
    return -1;
}

enum realloc_mode { system_allocator, hold_address, move_address };
static enum realloc_mode realloc_mode;
static size_t last_allocation;
static unsigned growth_events;

static void *checked_realloc(void *pointer, size_t bytes)
{
    if (fail_allocation()) return nullptr;
    if (realloc_mode == system_allocator) return realloc(pointer, bytes);
    size_t previous = last_allocation;
    last_allocation = bytes;
    if (realloc_mode == hold_address) {
        CHECK(bytes <= 16384);
        if (!pointer) return malloc(16384);
        ++growth_events;
        return pointer;
    }
    void *next = malloc(bytes);
    CHECK(next);
    if (pointer) {
        ++growth_events;
        memcpy(next, pointer, previous);
        free(pointer);
    }
    return next;
}

static bool fail_unmap;
static void *retained;
static size_t retained_size;
static int unmap_checked(void *address, size_t size)
{
    if (!fail_unmap) {
        if (address == retained) {
            CHECK(size == retained_size);
            retained = nullptr;
        }
        return munmap(address, size);
    }
    fail_unmap = false;
    retained = address;
    retained_size = size;
    errno = EIO;
    return -1;
}

static int fail_fd = -1;
static int checked_lock(int fd, int command, struct flock *range)
{
    if (fd != fail_fd || range->l_type != F_UNLCK) return fcntl(fd, command, range);
    fail_fd = -1;
    errno = EIO;
    return -1;
}

static bool fail_resize, interrupt_sync;
static int checked_ftruncate(int fd, off_t size)
{
    if (!fail_resize) return ftruncate(fd, size);
    fail_resize = false;
    errno = ENOSPC;
    return -1;
}

static int checked_fsync(int fd)
{
    if (!interrupt_sync) return fsync(fd);
    interrupt_sync = false;
    errno = EINTR;
    return -1;
}

#define malloc(n) checked_malloc(n)
#define calloc(n, s) checked_calloc(n, s)
#define realloc(p, n) checked_realloc(p, n)
#define strdup(s) checked_strdup(s)
#define getcwd(b, n) checked_getcwd(b, n)
#define stat(p, s) checked_stat(p, s)
#define fstat(fd, s) checked_fstat(fd, s)
#define munmap(a, n) unmap_checked(a, n)
#define fcntl(fd, cmd, range) checked_lock(fd, cmd, range)
#define ftruncate(fd, size) checked_ftruncate(fd, size)
#define fsync(fd) checked_fsync(fd)
#include "../mapped_file_io.c"
#undef malloc
#undef calloc
#undef realloc
#undef strdup
#undef getcwd
#undef stat
#undef fstat
#undef munmap
#undef fcntl
#undef ftruncate
#undef fsync

static void contents(const char *path, const char *expected)
{
    char bytes[8];
    FILE *fp = fopen(path, "rb");
    size_t n = strlen(expected);
    CHECK(fp && fread(bytes, 1, sizeof bytes, fp) == n && !memcmp(bytes, expected, n) && !fclose(fp));
}

static void backup_transfer(const char *source, const char *saved)
{
    mapped_file *f;
    mapped_edit_batch b = {0};
    CHECK(!mapped_file_open(&f, source, saved));
    CHECK(!f->cached.bytes && f->staging.view.file == -1 && access(saved, F_OK) == -1);
    interrupt_sync = true;
    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1) && !interrupt_sync);
    contents(source, "BAAA");
    contents(saved, "BAAA");
    int backup_fd = (int)f->staging.view.file;
    CHECK(backup_fd >= 0 && f->staging.view.bytes);
    CHECK(!mapped_edit_batch_add_erase(&b, 0, 4));
    CHECK(!mapped_file_execute_edit_batch(f, &b));
    CHECK(f->staging.view.file == backup_fd && !f->staging.view.bytes);
    contents(source, "");
    contents(saved, "");
    CHECK(!mapped_edit_batch_add_insert(&b, 0, "CCCC", 4));
    CHECK(!mapped_file_execute_edit_batch(f, &b));
    contents(source, "CCCC");
    contents(saved, "CCCC");
    fail_resize = true;
    CHECK(!mapped_edit_batch_add_insert(&b, 0, "D", 1));
    CHECK(mapped_file_execute_edit_batch(f, &b) == MAPPED_FILE_BACKUP_FAILED && errno == ENOSPC);
    CHECK(!mapped_file_close(f, true));
    contents(source, "CCCC");
    contents(saved, "CCCC");
    CHECK(!remove(saved));
}

static mapped_file_status unused_read(const uint8_t *data, size_t size, const void *args)
{
    (void)data; (void)size; (void)args;
    CHECK(false);
    return MAPPED_FILE_INVALID_ARGUMENT;
}

typedef struct {
    size_t index;
    size_t *next;
    char payload[23];
} copied_arguments;

static mapped_file_status verify_copied_arguments(const uint8_t *data, size_t size, const void *args)
{
    CHECK((uintptr_t)args % alignof(copied_arguments) != 0);
    copied_arguments value;
    memcpy(&value, args, sizeof value);
    CHECK(size == 4 && data[0] == 'A' && value.index == (*value.next)++);
    for (size_t i = 0; i < sizeof value.payload; ++i)
        CHECK(value.payload[i] == (char)('A' + (value.index + i) % 26));
    return MAPPED_FILE_OK;
}

static mapped_file_status read_tiny_argument(const uint8_t *data, size_t size, uint8_t expected)
{
    CHECK(size == 4 && data[0] == expected);
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(read_tiny_argument, (uint8_t, expected));
static_assert(sizeof(mapped_read_args_read_tiny_argument) == sizeof(uint8_t));

static void exercise_reallocation(mapped_file *file, enum realloc_mode mode)
{
    mapped_read_batch batch = {0};
    size_t next = 0;
    realloc_mode = mode;
    growth_events = 0;
    // Keep the copied pointer records unaligned through every growth.
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, read_tiny_argument, 'A'));
    enum { records = 192 };
    for (size_t index = 0; index < records; ++index) {
        copied_arguments args = {.next = &next, .index = index};
        for (size_t i = 0; i < sizeof args.payload; ++i)
            args.payload[i] = (char)('A' + (index + i) % 26);
        CHECK(!mapped_read_batch_add_raw(&batch, verify_copied_arguments, &args, sizeof args));
    }
    CHECK(growth_events >= 4 && mapped_read_batch_size(&batch) == records + 1);
    CHECK(batch.private_arena->used == 1 + records * sizeof(copied_arguments));
    realloc_mode = system_allocator;
    CHECK(!mapped_file_execute_read_batch(file, &batch, 0, 1) && next == records);
    CHECK(!batch.private_arena && !batch.private_status);
}

static mapped_file_status read_no_arguments(const uint8_t *data, size_t size)
{
    CHECK(size == 4 && data[0] == 'A');
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(read_no_arguments);

static mapped_file_status read_odd_argument(const uint8_t *data, size_t size, const void *args)
{
    const uint8_t *bytes = args;
    CHECK(size == 4 && bytes[0] == data[0] && bytes[8] == 'Z');
    return MAPPED_FILE_OK;
}

static void exercise_read_reserve(mapped_file *file)
{
    mapped_read_batch r = {.reuse = true};
    countdown = 1;
    CHECK(mapped_read_batch_reserve(&r, 1, 1) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(errno == ENOMEM && !r.private_arena && !countdown);
    CHECK(mapped_read_batch_add_raw(&r, unused_read, nullptr, 0) == MAPPED_FILE_OUT_OF_MEMORY);
    mapped_read_batch_clear(&r);

    // Force relocation with a copied argument already in the arena.
    realloc_mode = move_address;
    growth_events = 0;
    CHECK(!mapped_read_batch_reserve(&r, 1, 1));
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&r, read_tiny_argument, 'A'));
    uint8_t odd[9] = {'A', [8] = 'Z'};
    CHECK(!mapped_read_batch_reserve(&r, 130, 128 + sizeof odd));
    CHECK(growth_events == 1 && mapped_read_batch_size(&r) == 1);
    const size_t used = 129 + sizeof odd;
    const size_t needed = sizeof(batch_arena) + 131 * sizeof(read_job) + used;
    CHECK(r.private_arena->capacity >= needed && r.private_arena->capacity - needed < batch_alignment);
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass) CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&r, read_tiny_argument, 'A'));
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&r, read_no_arguments));
        CHECK(!mapped_read_batch_add_raw(&r, read_odd_argument, odd, sizeof odd));
        for (size_t i = 0; i < 128; ++i)
            CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&r, read_tiny_argument, 'A'));
        const read_job *jobs = (const void *)(r.private_arena + 1);
        CHECK(jobs[0].args_from_end == 1 && !jobs[1].args_from_end);
        CHECK(jobs[2].args_from_end == 1 + sizeof odd && jobs[130].args_from_end == used);
        CHECK(growth_events == 1 && r.private_arena->used == used);
        CHECK(!mapped_file_execute_read_batch(file, &r, 0, 1));
        CHECK(r.private_arena && !r.private_arena->used && !r.private_arena->count);
    }
    realloc_mode = system_allocator;

    batch_arena *retained_arena = r.private_arena;
    CHECK(!mapped_read_batch_add_raw(&r, unused_read, nullptr, 0));
    countdown = 1;
    CHECK(mapped_read_batch_reserve(&r, 8192, 0) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(!countdown && r.private_arena == retained_arena && mapped_read_batch_size(&r) == 1);
    CHECK(mapped_file_execute_read_batch(file, &r, 0, 1) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(r.private_arena == retained_arena && !mapped_read_batch_size(&r));
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&r, read_no_arguments));
    CHECK(!mapped_file_execute_read_batch(file, &r, 0, 1));
    mapped_read_batch_free(&r);

    // The record and bytes fit the limit alone, but leave no room for the header.
    size_t maximum = (size_t)PTRDIFF_MAX / batch_alignment * batch_alignment;
    CHECK(mapped_read_batch_reserve(&r, 1, maximum - sizeof(read_job)) == MAPPED_FILE_INVALID_ARGUMENT);
    mapped_read_batch_free(&r);
}

static void exercise_packed_records(mapped_file *file)
{
    mapped_read_batch reads = {0};
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&reads, read_no_arguments));
    CHECK(reads.private_arena && !reads.private_arena->used);
    uint8_t expected = 'A';
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&reads, read_tiny_argument, expected++));
    CHECK(expected == 'B' && reads.private_arena->used == 1);
    CHECK(!mapped_file_execute_read_batch(file, &reads, 0, 1));

    // Force growth with adjacent, deliberately unaligned edit payloads.
    mapped_edit_batch edits = {0};
    enum { inserts = 512 };
    for (size_t i = 0; i < inserts; ++i) {
        uint8_t value = (uint8_t)i;
        CHECK(!mapped_edit_batch_add_insert(&edits, 0, &value, 1));
    }
    CHECK(!mapped_edit_batch_add_erase(&edits, 0, 4));
    CHECK(edits.private_arena->used == inserts);
    const batch_arena *arena = edits.private_arena;
    const edit_record *items = (const void *)(arena + 1);
    for (size_t i = 0; i < inserts; ++i) {
        CHECK(items[i].payload_from_end == i + 1);
        const uint8_t *value = batch_bytes(arena, items[i].payload_from_end);
        CHECK(*value == (uint8_t)i);
    }
    CHECK(!items[inserts].payload_from_end);
    mapped_edit_batch_free(&edits);
}

static void pool_allocations(mapped_file *file)
{
    mapped_read_batch batch = {.reuse = true};
    for (size_t i = 0; i < 2; ++i)
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, read_no_arguments));
    CHECK(!mapped_file_execute_read_batch(file, &batch, 0, 2));
    worker **original = workers;
    CHECK(started == 1 && workers[0] && !workers[1]);
    // Fail the pointer table, then each new worker in turn, including
    // rollback after a new worker has started.
    for (unsigned fail_at = 1; fail_at <= 3; ++fail_at) {
        for (size_t i = 0; i < 4; ++i)
            CHECK(!mapped_read_batch_add_raw(&batch, unused_read, nullptr, 0));
        countdown = fail_at;
        CHECK(mapped_file_execute_read_batch(file, &batch, 0, 4) == MAPPED_FILE_OUT_OF_MEMORY);
        CHECK(!countdown && errno == ENOMEM && !mapped_read_batch_size(&batch));
        CHECK(started == 1 && ready == 1 && workers == original && atomic_load(&fault_workers) == original);
        for (size_t i = 0; i < 2; ++i)
            CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, read_no_arguments));
        CHECK(!mapped_file_execute_read_batch(file, &batch, 0, 2));
    }
    worker *first_worker = workers[0];
    for (size_t i = 0; i < 4; ++i)
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, read_no_arguments));
    CHECK(!mapped_file_execute_read_batch(file, &batch, 0, 4));
    CHECK(started == 3 && workers[0] == first_worker && !workers[3]);
    mapped_read_batch_free(&batch);
}

static void allocation(const char *source, const char *saved)
{
    mapped_read_batch r = {0};
    mapped_edit_batch e = {0};
    mapped_file *f;
    for (unsigned i = 1; i <= 4; ++i) {
        countdown = i;
        CHECK(mapped_file_open(&f, source, saved) == MAPPED_FILE_OUT_OF_MEMORY);
        CHECK(errno == ENOMEM && !f && !countdown);
    }
    fail_getcwd = true;
    CHECK(mapped_file_open(&f, source, saved) == MAPPED_FILE_IO_ERROR && errno == EIO && !f);
    fail_getcwd = false;
    fail_stat = true;
    CHECK(mapped_file_open(&f, source, saved) == MAPPED_FILE_IO_ERROR && errno == EIO && !f);
    fail_stat = false;
    fail_fstat = true;
    CHECK(mapped_file_open(&f, source, saved) == MAPPED_FILE_IO_ERROR && errno == EIO && !f);
    fail_fstat = false;
    CHECK(!mapped_file_open(&f, source, saved));

    countdown = 1;
    CHECK(mapped_read_batch_add_raw(&r, unused_read, nullptr, 0) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(errno == ENOMEM && !r.private_arena && !countdown);
    CHECK(mapped_read_batch_add_raw(&r, unused_read, nullptr, 0) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(mapped_file_execute_read_batch(f, &r, 0, 1) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(!r.private_arena && !r.private_status);

    countdown = 1;
    CHECK(mapped_edit_batch_add_erase(&e, 0, 1) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(errno == ENOMEM && !e.private_arena && !countdown);
    CHECK(mapped_edit_batch_add_overwrite(&e, 0, "x", 1) == MAPPED_FILE_OUT_OF_MEMORY);
    mapped_edit_batch_clear(&e);
    CHECK(!mapped_edit_batch_add_overwrite(&e, 0, "B", 1));
    struct mapped_batch_arena *arena = e.private_arena;
    char bytes[4096] = {0};
    countdown = 1;
    CHECK(mapped_edit_batch_add_insert(&e, 0, bytes, sizeof bytes) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(e.private_arena == arena && mapped_edit_batch_size(&e) == 1);
    CHECK(mapped_file_execute_edit_batch(f, &e) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(!e.private_arena && !e.private_status);

    CHECK(!mapped_edit_batch_add_overwrite(&e, 0, "B", 1));
    countdown = 1;
    CHECK(mapped_file_execute_edit_batch(f, &e) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(!e.private_arena && !e.private_status && access(saved, F_OK) == -1 && errno == ENOENT);
    int fd = open(source, O_RDONLY);
    char result[4];
    CHECK(fd >= 0 && read(fd, result, sizeof result) == 4 && !memcmp(result, "AAAA", 4) && !close(fd));
    exercise_reallocation(f, hold_address);
    exercise_reallocation(f, move_address);
    exercise_read_reserve(f);
    exercise_packed_records(f);
    pool_allocations(f);
    mapped_file_close(f, true);
}

static void recovery(const char *source, const char *saved, bool unlock_error)
{
    mapped_file *f;
    mapped_edit_batch b = {0};
    CHECK(!mapped_file_open(&f, source, saved));

    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1));
    int original = (int)f->cached.file;
    if (unlock_error) {
        fail_fd = original;
        CHECK(mapped_file_execute_atomic_overwrite(f, 1, "D", 1) == MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED);
        CHECK(errno == EIO && fail_fd == -1 && f->cached.file == -1);
        CHECK(f->staging.failed && !f->staging.view.bytes && !f->staging.view.mapped_size);
        CHECK(fcntl(original, F_GETFD) < 0 && errno == EBADF);
        CHECK(!mapped_file_refresh(f));
        CHECK(mapped_file_execute_atomic_overwrite(f, 1, "!", 1) == MAPPED_FILE_INVALID_STATE);
        CHECK(!mapped_file_close(f, true));
        contents(source, "BDAA");
        contents(saved, "BDAA");
    } else {
        // The retained mapping in close must be released or reported.
        fail_unmap = true;
        CHECK(mapped_file_close(f, true) == MAPPED_FILE_IO_ERROR && errno == EIO);
        CHECK(retained && retained_size == 4);
        CHECK(!unmap_checked(retained, retained_size));
        contents(source, "BAAA");
        contents(saved, "BAAA");
    }
    CHECK(!remove(saved));
    mapped_edit_batch_free(&b);
}

static mapped_file_status observe(const uint8_t *data, size_t size)
{
    CHECK(size == 4 && data[0] == 'A');
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(observe);

static void retire_read(const char *source)
{
    mapped_file *f;
    mapped_read_batch b = {0};
    CHECK(!mapped_file_open(&f, source, "mfio-unused.bak"));

    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, observe));
    CHECK(!mapped_file_execute_read_batch(f, &b, 0, 2) && f->cached.bytes && f->cached.mapped_size == 4);
    fail_unmap = true;
    CHECK(mapped_file_execute_atomic_overwrite(f, 0, "!", 1) == MAPPED_FILE_IO_ERROR && errno == EIO);
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, observe));
    CHECK(f->state == refresh_required && !retained && mapped_file_execute_read_batch(f, &b, 0, 2) == MAPPED_FILE_INVALID_STATE);
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, observe));
    CHECK(!mapped_file_refresh(f) && !retained && !mapped_file_execute_read_batch(f, &b, 0, 2));
    fail_fd = (int)f->cached.file;
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, observe));
    CHECK(mapped_file_execute_read_batch(f, &b, 0, 2) == MAPPED_FILE_IO_ERROR && errno == EIO);
    CHECK(f->state == refresh_required && !f->cached.bytes && !f->cached.mapped_size && f->cached.file == -1);
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, observe));
    CHECK(!mapped_file_refresh(f) && !mapped_file_execute_read_batch(f, &b, 0, 2));
    fail_unmap = true;
    CHECK(mapped_file_refresh(f) == MAPPED_FILE_IO_ERROR && retained && f->state == refresh_required);
    mapped_file_close(f, true);
    CHECK(!retained);
    mapped_read_batch_free(&b);
}

static void restore_metadata(const char *source)
{
    struct stat before;
    CHECK(!stat(source, &before));
#ifdef __APPLE__
    struct timespec times[] = {before.st_atimespec, before.st_mtimespec};
#else
    struct timespec times[] = {before.st_atim, before.st_mtim};
#endif
    mapped_file *f;
    mapped_read_batch b = {0};
    CHECK(!mapped_file_open(&f, source, "mfio-unused.bak"));

    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, observe));
    CHECK(!truncate(source, 2));
    CHECK(mapped_file_execute_atomic_overwrite(f, 1, "!", 1) == MAPPED_FILE_CHANGED);
    CHECK(!truncate(source, 4) && !utimensat(AT_FDCWD, source, times, 0));
    metadata reverted = {0};
    CHECK(!inspect_path(source, &reverted) && reverted.size == f->cached.baseline.size &&
          same_time(&reverted, &f->cached.baseline));
    CHECK(mapped_file_execute_atomic_overwrite(f, 1, "!", 1) == MAPPED_FILE_CHANGED);
    CHECK(!mapped_file_execute_read_batch(f, &b, 0, 2));
    CHECK(mapped_file_execute_atomic_overwrite(f, 1, "!", 1) == MAPPED_FILE_CHANGED);
    CHECK(!mapped_file_refresh(f));
    CHECK(!mapped_file_execute_atomic_overwrite(f, 1, "!", 1));
    mapped_read_batch_free(&b);
    mapped_file_close(f, true);
}

static void reject_callback_store(int signal_number)
{
    _Exit(signal_number == SIGSEGV ? 42 : 41);
}

static mapped_file_status attempt_callback_store(const uint8_t *data, size_t size)
{
    CHECK(size == 4 && data[0] == 'B');
    *(volatile uint8_t *)(uintptr_t)data = 'C';
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(attempt_callback_store);

static void read_only_child(const char *source, const char *saved)
{
    struct sigaction action = {.sa_handler = reject_callback_store};
    CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGSEGV, &action, nullptr));
    mapped_file *f;
    CHECK(!mapped_file_executor_set_single_instance());
    CHECK(!mapped_file_open(&f, source, saved));
    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1));
    mapped_read_batch reads = {0};
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&reads, attempt_callback_store));
    // Darwin may report a mapped protection fault as SIGBUS.
    mapped_file_status status = mapped_file_execute_read_batch(f, &reads, 0, 1);
    _Exit(status == MAPPED_FILE_FAULT ? 42 : 43);
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "--read-only-child")) read_only_child(argv[2], argv[3]);
    CHECK(argc == 2);
    char source[] = "resource-XXXXXX", saved[sizeof source + 4];
    int fd = mkstemp(source);
    CHECK(fd >= 0 && write(fd, "AAAA", 4) == 4 && !close(fd));
    snprintf(saved, sizeof saved, "%s.bak", source);
    test_lock_path = getenv("MFIO_SIGNAL_LOCK_PATH");
    CHECK(test_lock_path ? !mapped_file_executor_set_lock_path(test_lock_path) : !mapped_file_executor_set_single_instance());
    if (!strcmp(argv[1], "allocation")) {
        allocation(source, saved);
        restore_metadata(source);
    }
    else if (!strcmp(argv[1], "backup_transfer")) backup_transfer(source, saved);
    else if (!strcmp(argv[1], "retire_read")) {
        retire_read(source);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            execl(argv[0], argv[0], "--read-only-child", source, saved, (char *)nullptr);
            _Exit(44);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 42);
        contents(source, "BAAA");
        contents(saved, "BAAA");
        CHECK(!remove(saved));
    }
    else {
        CHECK(!strcmp(argv[1], "data_unlock") || !strcmp(argv[1], "unmap"));
        recovery(source, saved, !strcmp(argv[1], "data_unlock"));
    }
    CHECK(!mapped_file_executor_shutdown() && !unlink(source));
    CHECK(access(saved, F_OK) == -1 && errno == ENOENT);
    printf("PASS %s\n", argv[1]);
}
