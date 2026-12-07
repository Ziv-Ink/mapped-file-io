/* Included by read.c to reuse the native thread and fixture helpers. */

typedef struct {
    mapped_test_point point;
    int result;
} fault_step;

static const fault_step *fault_steps;
static size_t fault_count, next_fault;
static const void *reserved_slot, *evicted_slot;
static bool record_slots;
static event *writer_waiting, *read_retry;
static event *flush_entered, *flush_proceed, *unlock_entered, *unlock_proceed;
static bool inject_atomic_fault;
#if defined(_WIN32)
static volatile LONG mapping_count;
#else
static atomic_uint mapping_count;
static int atomic_file = -1;
#endif

static void set_faults(const fault_step *steps, size_t count)
{
    CHECK(next_fault == fault_count);
    fault_steps = steps;
    fault_count = count;
    next_fault = 0;
}

#define SET_FAULTS(steps) set_faults(steps, sizeof(steps) / sizeof((steps)[0]))

static void finish_faults(void)
{
    set_faults(NULL, 0);
}

static unsigned maps(void)
{
#if defined(_WIN32)
    return (unsigned)InterlockedCompareExchange(&mapping_count, 0, 0);
#else
    return atomic_load(&mapping_count);
#endif
}

int mapped_test_hook(mapped_test_point point, const void *address, size_t size)
{
    if (point == TEST_LISTENER_WAIT || point == TEST_LISTENER_RESET || point == TEST_DISPATCHER_SENT) {
        return 0;
    }
    if (point == TEST_MAP) {
#if defined(_WIN32)
        InterlockedIncrement(&mapping_count);
#else
        atomic_fetch_add(&mapping_count, 1);
#endif
    }
    if (point == TEST_RESERVE_FILE && record_slots) {
        reserved_slot = address;
    }
    if (point == TEST_EVICT_FILE && record_slots) {
        evicted_slot = address;
    }
    if (point == TEST_BEFORE_READ_PIN && current_read_job && current_read_job->before_pin) {
        event_set(current_read_job->before_pin);
        CHECK(event_wait(current_read_job->resume_pin, timeout_ms));
        current_read_job->before_pin = NULL;
    }
    if (point == TEST_WRITER_WAITING && writer_waiting) {
        event_set(writer_waiting);
    }
    if (point == TEST_READ_RETRY && read_retry) {
        event_set(read_retry);
    }
    if (point == TEST_FLUSH_FILE && flush_entered) {
        event_set(flush_entered);
        CHECK(event_wait(flush_proceed, timeout_ms));
    }
    if (point == TEST_UNLOCK && unlock_entered) {
        event_set(unlock_entered);
        CHECK(event_wait(unlock_proceed, timeout_ms));
    }
    if (point == TEST_ATOMIC_STORE && inject_atomic_fault) {
        CHECK(size == 4 || size == 8);
#if defined(_WIN32)
        const ULONG_PTR parameters[] = {1, (ULONG_PTR)address, ERROR_WRITE_FAULT};
        RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, parameters);
#else
        CHECK(ftruncate(atomic_file, 0) == 0);
        const uint8_t byte = *(const volatile uint8_t *)address;
        (void)byte;
#endif
        CHECK(false);
    }
    if (next_fault < fault_count && fault_steps[next_fault].point == point) {
        return fault_steps[next_fault++].result;
    }
    return 0;
}

static void test_recovery_contention(bool full_pool)
{
    enum { other_files = 9 };
    char path[80], others[other_files][80];
    const size_t page = mapping_page_size();
    size_t recovered = 3 * page;
    make_file(path, sizeof(path), 0, recovered);

    event fault_now, finish_old, finish_new, before_pin, resume_pin, queued, retry, free_pool;
    event_init(&fault_now);
    event_init(&finish_old);
    event_init(&finish_new);
    event_init(&before_pin);
    event_init(&resume_pin);
    event_init(&queued);
    event_init(&retry);
    event_init(&free_pool);
    writer_waiting = &queued;
    read_retry = &retry;

    read_job extra[other_files], faulting[2], old, fresh;
    if (full_pool) {
        for (unsigned i = 0; i < other_files; ++i) {
            make_file(others[i], sizeof(others[i]), i + 1, 13);
            start_job(&extra[i], others[i], 13, &free_pool, false);
            CHECK(event_wait(&extra[i].entered, timeout_ms));
        }
    }
    const unsigned initial_maps = maps();
    start_job(&old, path, recovered, &finish_old, false);
    CHECK(event_wait(&old.entered, timeout_ms));
    for (unsigned i = 0; i < 2; ++i) {
        start_job(&faulting[i], path, recovered, &fault_now, true);
        CHECK(event_wait(&faulting[i].entered, timeout_ms));
        CHECK(faulting[i].view == old.view);
    }
    CHECK(maps() == initial_maps + 1);

#if !defined(_WIN32)
    recovered = page;
#endif
    read_job between = {
        .path = path, .size = recovered + 1, .proceed = &finish_new,
        .before_pin = &before_pin, .resume_pin = &resume_pin
    };
    start_read_thread(&between);
    CHECK(event_wait(&before_pin, timeout_ms));
    write_job writer;
    start_writer(&writer, path);
    CHECK(event_wait(&queued, timeout_ms));

#if !defined(_WIN32)
    const int file = open(path, O_RDWR);
    CHECK(file >= 0);
    CHECK(ftruncate(file, (off_t)recovered) == 0);
    CHECK(close(file) == 0);
#endif
    event_set(&fault_now);
    for (unsigned i = 0; i < 2; ++i) {
        finish_job(&faulting[i], MAPPED_ERR_MAPPING_FAULT);
    }
    event_set(&resume_pin);
    CHECK(event_wait(&retry, timeout_ms));
    start_job(&fresh, path, recovered + 1, &finish_new, false);
    CHECK(!event_wait(&fresh.entered, quiet_ms));
    CHECK(!event_wait(&between.entered, 0) && !event_wait(&writer.finished, 0));
    event_set(&finish_old);
    finish_job(&old, MAPPED_ERR_VIEW_INVALIDATED);
    finish_writer(&writer);
    CHECK(event_wait(&between.entered, timeout_ms) && event_wait(&fresh.entered, timeout_ms));
    CHECK(between.view == fresh.view && maps() == initial_maps + 2);
    event_set(&finish_new);
    finish_job(&fresh, 37);
    finish_job(&between, 37);

    if (full_pool) {
        event_set(&free_pool);
        for (unsigned i = 0; i < other_files; ++i) {
            finish_job(&extra[i], 37);
            CHECK(remove(others[i]) == 0);
        }
    }
    event_destroy(&free_pool);
    event_destroy(&retry);
    event_destroy(&queued);
    event_destroy(&resume_pin);
    event_destroy(&before_pin);
    event_destroy(&finish_new);
    event_destroy(&finish_old);
    event_destroy(&fault_now);
    CHECK(remove(path) == 0);
}

static void test_recovery_race(void) { test_recovery_contention(false); }
static void test_recovery_full(void) { test_recovery_contention(true); }

static void test_mapping_errors(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    int calls = 0;
    const fault_step map_failure[] = {{TEST_MAP, -EIO}};
    SET_FAULTS(map_failure);
    CHECK(mapped_read(path, count_read, &calls) == MAPPED_ERR_MAP && calls == 0);
    finish_faults();
    CHECK(mapped_read(path, count_read, &calls) == 37 && calls == 1);

    const fault_step unmap_failure[] = {{TEST_UNMAP, -EIO}};
    SET_FAULTS(unmap_failure);
#if defined(_WIN32)
    CHECK(mapped_read(path, count_read, &calls) == MAPPED_ERR_MAP && calls == 2);
#else
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_erase(0, 1) == MAPPED_ERR_MAP);
    CHECK(mapped_write_end() == MAPPED_ERR_MAP);
    CHECK(mapped_read(path, count_read, &calls) == 37 && calls == 2);
#endif
    finish_faults();
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_erase(0, 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(path, (const uint8_t *)"RRRRRRRRRRRR", 12);
    CHECK(remove(path) == 0);
}

static int fail_read_view(const uint8_t *data, size_t size, void *opaque)
{
    CHECK(size != 0);
#if defined(_WIN32)
    (void)opaque;
    const ULONG_PTR parameters[] = {0, (ULONG_PTR)data, ERROR_READ_FAULT};
    RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, parameters);
#else
    CHECK(ftruncate(*(const int *)opaque, 0) == 0);
    const uint8_t value = *(const volatile uint8_t *)data;
    (void)value;
#endif
    CHECK(false);
    return MAPPED_OK;
}

static void test_retired_view_unmap_failure(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    void *argument = NULL;
#if !defined(_WIN32)
    const int file = open(path, O_RDWR);
    CHECK(file >= 0);
    argument = (void *)&file;
#endif
    const fault_step unmap_failure[] = {{TEST_UNMAP, -EIO}};
    SET_FAULTS(unmap_failure);
    CHECK(mapped_read(path, fail_read_view, argument) == MAPPED_ERR_MAPPING_FAULT);
    finish_faults();
#if !defined(_WIN32)
    CHECK(close(file) == 0);
#endif
    int calls = 0;
    CHECK(mapped_read(path, count_read, &calls) == MAPPED_ERR_MAP && calls == 0);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_insert(0, (const uint8_t *)"R", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    CHECK(mapped_read(path, count_read, &calls) == 37 && calls == 1);
    CHECK(remove(path) == 0);
}

static void test_eviction_order(void)
{
    char paths[12][80];
    const void *slots[10];
    int calls = 0;
    record_slots = true;
    for (unsigned i = 0; i < 12; ++i) {
        make_file(paths[i], sizeof(paths[i]), i, 13);
        if (i < 10) {
            CHECK(mapped_read(paths[i], count_read, &calls) == 37);
            slots[i] = reserved_slot;
            CHECK(slots[i] && !evicted_slot);
        }
    }
    CHECK(mapped_read(paths[0], count_read, &calls) == 37);
    CHECK(reserved_slot == slots[0]);
    CHECK(mapped_read(paths[10], count_read, &calls) == 37);
    CHECK(evicted_slot == slots[1] && reserved_slot == slots[1]);
    CHECK(mapped_read(paths[11], count_read, &calls) == 37);
    CHECK(evicted_slot == slots[2] && reserved_slot == slots[2]);
    for (unsigned i = 0; i < 12; ++i) {
        CHECK(remove(paths[i]) == 0);
    }
}

static bool can_lock_exclusively(const char *path)
{
#if defined(_WIN32)
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, share, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    OVERLAPPED operation = {0};
    const bool locked = LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                                  0, MAXDWORD, MAXDWORD, &operation) != 0;
    CHECK(locked || GetLastError() == ERROR_LOCK_VIOLATION);
    CHECK(CloseHandle(file));
    return locked;
#elif defined(F_OFD_SETLK)
    const int file = open(path, O_RDWR);
    CHECK(file >= 0);
    struct flock range = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    const bool locked = fcntl(file, F_OFD_SETLK, &range) == 0;
    CHECK(locked || errno == EAGAIN || errno == EACCES);
    CHECK(close(file) == 0);
    return locked;
#else
    (void)path;
    fputs("The test requires SDK support for open-file-description locks\n", stderr);
    exit(1);
#endif
}

static void test_lock_lifetime(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    event first_exit, second_exit, flushing, unlocking, finish_flush, finish_unlock;
    event_init(&first_exit);
    event_init(&second_exit);
    event_init(&flushing);
    event_init(&unlocking);
    event_init(&finish_flush);
    event_init(&finish_unlock);
    read_job first, second, queued_read;
    start_job(&first, path, 13, &first_exit, false);
    start_job(&second, path, 13, &second_exit, false);
    CHECK(event_wait(&first.entered, timeout_ms) && event_wait(&second.entered, timeout_ms));
    CHECK(!can_lock_exclusively(path));
    event_set(&first_exit);
    finish_job(&first, 37);
    CHECK(!can_lock_exclusively(path));
    event_set(&second_exit);
    finish_job(&second, 37);
    CHECK(can_lock_exclusively(path));

    flush_entered = &flushing;
    flush_proceed = &finish_flush;
    unlock_entered = &unlocking;
    unlock_proceed = &finish_unlock;
    write_job writer;
    start_writer(&writer, path);
    CHECK(event_wait(&flushing, timeout_ms));
    CHECK(!can_lock_exclusively(path));
    start_job(&queued_read, path, 14, NULL, false);
    CHECK(!event_wait(&queued_read.entered, quiet_ms));
    event_set(&finish_flush);
    CHECK(event_wait(&unlocking, timeout_ms));
    CHECK(!can_lock_exclusively(path));
    CHECK(!event_wait(&queued_read.entered, quiet_ms));
    event_set(&finish_unlock);
    finish_writer(&writer);
    finish_job(&queued_read, 37);
    CHECK(can_lock_exclusively(path));
    CHECK(remove(path) == 0);
    event_destroy(&first_exit);
    event_destroy(&second_exit);
    event_destroy(&flushing);
    event_destroy(&unlocking);
    event_destroy(&finish_flush);
    event_destroy(&finish_unlock);
}

static void test_lock_failures(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    int calls = 0;
    const fault_step lock_failure[] = {{TEST_LOCK, -EIO}};
    SET_FAULTS(lock_failure);
    CHECK(mapped_read(path, count_read, &calls) == MAPPED_ERR_LOCK && calls == 0);
    finish_faults();
    SET_FAULTS(lock_failure);
    CHECK(mapped_write_begin(path) == MAPPED_ERR_LOCK);
    CHECK(mapped_write_end() == MAPPED_ERR_NO_WRITE_SESSION);
    finish_faults();

#if !defined(_WIN32)
    const fault_step interrupted[] = {{TEST_LOCK, -EINTR}};
    SET_FAULTS(interrupted);
    CHECK(mapped_read(path, count_read, &calls) == 37 && calls == 1);
    finish_faults();
#endif
    const fault_step unlock_failure[] = {{TEST_UNLOCK, -EIO}};
    SET_FAULTS(unlock_failure);
    CHECK(mapped_read(path, count_read, &calls) == MAPPED_ERR_LOCK);
    finish_faults();
    CHECK(can_lock_exclusively(path));

    const fault_step two_failures[] = {{TEST_MAP, -EIO}, {TEST_UNLOCK, -EIO}};
    /* Read a second file to force view construction on both backends. */
    char second[80];
    make_file(second, sizeof(second), 1, 13);
    SET_FAULTS(two_failures);
    CHECK(mapped_read(second, count_read, &calls) == MAPPED_ERR_MAP);
    finish_faults();
    SET_FAULTS(unlock_failure);
    CHECK(mapped_write_begin(second) == MAPPED_OK);
    CHECK(mapped_erase(14, 1) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_end() == MAPPED_ERR_INVALID_ARGUMENT);
    finish_faults();
    CHECK(can_lock_exclusively(second));
    check_view(second, (const uint8_t *)"RRRRRRRRRRRRR", 13);
    CHECK(remove(second) == 0 && remove(path) == 0);
}

static void test_edit_failures(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 4);
    const uint8_t *bytes = (const uint8_t *)"XYZ";
    const fault_step resize_failure[] = {{TEST_RESIZE, -EIO}};
    SET_FAULTS(resize_failure);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_insert(1, bytes, 3) == MAPPED_ERR_IO);
    CHECK(mapped_write_end() == MAPPED_ERR_IO);
    finish_faults();
    check_view(path, (const uint8_t *)"RRRR", 4);

    const fault_step insert_failure[] = {{TEST_RESIZE, 0}, {TEST_TRANSFER, -EIO}};
    SET_FAULTS(insert_failure);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_insert(1, bytes, 3) == MAPPED_ERR_WRITE_INCOMPLETE);
    CHECK(mapped_write_end() == MAPPED_ERR_WRITE_INCOMPLETE);
    finish_faults();
    FILE *input = fopen(path, "rb");
    CHECK(input && fseek(input, 0, SEEK_END) == 0 && ftell(input) == 7);
    CHECK(fseek(input, 0, SEEK_SET) == 0);
    char prefix[4];
    CHECK(fread(prefix, 1, sizeof(prefix), input) == sizeof(prefix));
    CHECK(memcmp(prefix, "RRRR", sizeof(prefix)) == 0 && fclose(input) == 0);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(0, (const uint8_t *)"RRRSTUV", 7) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);

    SET_FAULTS(resize_failure);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_erase(0, 1) == MAPPED_ERR_WRITE_INCOMPLETE);
    CHECK(mapped_write_end() == MAPPED_ERR_WRITE_INCOMPLETE);
    finish_faults();
    check_view(path, (const uint8_t *)"RRSTUVV", 7);

    const fault_step short_transfer[] = {
#if !defined(_WIN32)
        {TEST_TRANSFER, -EINTR},
#endif
        {TEST_TRANSFER, 1}, {TEST_TRANSFER, 1}, {TEST_TRANSFER, 0}
    };
    SET_FAULTS(short_transfer);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(7, bytes, 3) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    finish_faults();
    check_view(path, (const uint8_t *)"RRSTUVVXYZ", 10);

    const fault_step flush_failure[] = {{TEST_FLUSH_FILE, -EIO}, {TEST_UNLOCK, -EIO}};
    SET_FAULTS(flush_failure);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(10, bytes, 3) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_ERR_FLUSH_FAILED);
    finish_faults();
    CHECK(can_lock_exclusively(path));
    check_view(path, (const uint8_t *)"RRSTUVVXYZXYZ", 13);
    CHECK(remove(path) == 0);
}

static void test_injected_atomic_fault(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 8);
#if !defined(_WIN32)
    atomic_file = open(path, O_RDWR);
    CHECK(atomic_file >= 0);
#endif
    inject_atomic_fault = true;
    CHECK(mapped_atomic_write(path, 1, (const uint8_t *)"X", 1) == MAPPED_ERR_MAPPING_FAULT);
    CHECK(can_lock_exclusively(path));
    CHECK(mapped_atomic_write(path, 17, (const uint8_t *)"X", 1) == MAPPED_ERR_WRITE_INCOMPLETE);
    inject_atomic_fault = false;
#if !defined(_WIN32)
    CHECK(close(atomic_file) == 0);
#endif
    CHECK(can_lock_exclusively(path));
    make_file(path, sizeof(path), 0, 8);
    CHECK(mapped_atomic_write(path, 1, (const uint8_t *)"Y", 1) == MAPPED_OK);
    check_view(path, (const uint8_t *)"RYRRRRRR", 8);
    CHECK(remove(path) == 0);
}

#if defined(_WIN32)
static void test_write_view_fallback(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 4);
    const fault_step fallback[] = {{TEST_MAP, -EIO}, {TEST_TRANSFER, 0}, {TEST_FLUSH_FILE, 0}};
    SET_FAULTS(fallback);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(0, (const uint8_t *)"X", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    finish_faults();
    check_view(path, (const uint8_t *)"XRRR", 4);

    const fault_step ordered[] = {
        {TEST_MAP, 0}, {TEST_FLUSH_VIEW, 0}, {TEST_UNMAP, 0}, {TEST_FLUSH_FILE, 0}, {TEST_UNLOCK, 0}
    };
    SET_FAULTS(ordered);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(1, (const uint8_t *)"Y", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    finish_faults();
    check_view(path, (const uint8_t *)"XYRR", 4);
    CHECK(remove(path) == 0);
}
#endif
