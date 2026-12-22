// POSIX regression coverage for version collisions, planning and worker faults.
#define MAPPED_FILE_TEST_HOOKS
#include "../mapped_file_io.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)
static const char *cut;
static size_t cut_length;
static bool injected, reject_alloc;
static const char original[] = "optimized.source", stage[] = "optimized.backup";

bool mapped_file_test_fail(const char *point, size_t offset, size_t length)
{
    (void)offset;
    (void)length;
    if (cut && !strcmp(cut, point)) {
        CHECK(!truncate(!strcmp(cut, "editing") ? original : stage, (off_t)cut_length));
        injected = true;
    }
    return reject_alloc && !strcmp(point, "batch_alloc");
}

static uint8_t *expected, *scratch;
static size_t bytes, stride;

static void verify(const char *name)
{
    FILE *f = fopen(name, "rb");
    CHECK(f && fread(scratch, 1, bytes, f) == bytes && fgetc(f) == EOF && !ferror(f));
    CHECK(!fclose(f) && !memcmp(scratch, expected, bytes));
}

static mapped_file *start(void)
{
    memset(expected, 7, bytes);
    FILE *f = fopen(original, "wbx");
    CHECK(f && fwrite(expected, 1, bytes, f) == bytes && !fclose(f));
    CHECK(access(stage, F_OK) && errno == ENOENT);
    mapped_file *object;
    CHECK(!mapped_file_open(&object, original, stage));
    mapped_edit_batch b = {0};
    CHECK(!mapped_edit_batch_add_overwrite(&b, 0, expected, 1));
    CHECK(!mapped_file_execute_edit_batch(object, &b));
    return object;
}

static void submit(mapped_edit_batch *batch, size_t n)
{
    CHECK(!mapped_edit_batch_reserve(batch, n, 33*n));
    static unsigned generation;
    ++generation;
    reject_alloc = true;
    for (size_t j = 0; j < n; ++j) {
        size_t i = j*113 % n;
        uint8_t data[33];
        memset(data, (int)((i+generation)%251), sizeof data);
        CHECK(!mapped_edit_batch_add_overwrite(batch, stride*i, data, sizeof data));
        memcpy(expected + stride*i, data, sizeof data);
    }
    reject_alloc = false;
}

static mapped_file_status check_read(const uint8_t *data, size_t n, const void *arg)
{
    CHECK(n == bytes && data[0] == *(const uint8_t *)arg);
    return MAPPED_FILE_OK;
}

static void reuse_after_allocation_failure(mapped_file *f)
{
    mapped_read_batch r = {.reuse = true};
    mapped_edit_batch e = {.reuse = true};
    CHECK(!mapped_read_batch_add_raw(&r, check_read, expected, 1));
    CHECK(!mapped_edit_batch_add_overwrite(&e, 0, expected, 1));
    CHECK(!mapped_file_execute_read_batch(f, &r, 0, 1));
    CHECK(!mapped_file_execute_edit_batch(f, &e));
    // Force the next growth to fail, then reuse the original capacity
    // with all further batch allocations still forbidden.
    reject_alloc = true;
    CHECK(mapped_read_batch_add_raw(&r, check_read, expected, bytes) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(mapped_edit_batch_add_insert(&e, 0, expected, bytes) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(mapped_file_execute_read_batch(f, &r, 0, 1) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(mapped_file_execute_edit_batch(f, &e) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(!mapped_read_batch_add_raw(&r, check_read, expected, 1));
    CHECK(!mapped_edit_batch_add_overwrite(&e, 0, expected, 1));
    CHECK(!mapped_file_execute_read_batch(f, &r, 0, 1));
    CHECK(!mapped_file_execute_edit_batch(f, &e));
    reject_alloc = false;
    mapped_read_batch_free(&r);
    mapped_edit_batch_free(&e);
}

static void overwrite_and_restore_time(mapped_file *f)
{
    int fd = open(original, O_WRONLY);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st));
#ifdef __APPLE__
    struct timespec times[] = {st.st_atimespec, st.st_mtimespec};
#else
    struct timespec times[] = {st.st_atim, st.st_mtim};
#endif
    ++expected[77];
    CHECK(pwrite(fd, expected+77, 1, 77) == 1 && !futimens(fd, times) && !fsync(fd) && !close(fd));
    CHECK(!mapped_file_refresh(f));
    CHECK(same_version(&f->write_version, &f->synchronized_source));
}

static void refresh_collision(mapped_file *f, bool atomic)
{
    overwrite_and_restore_time(f);
    mapped_edit_batch b = {0};
    CHECK(!mapped_file_execute_edit_batch(f, &b) && f->rebuild_stage);
    ++expected[128];
    if (atomic) CHECK(!mapped_file_execute_atomic_overwrite(f, 128, expected+128, 1));
    else {
        CHECK(!mapped_edit_batch_add_overwrite(&b, 128, expected+128, 1));
        CHECK(!mapped_file_execute_edit_batch(f, &b));
    }
    CHECK(!f->rebuild_stage);
    verify(original);
    verify(stage);
}

static void run_fault(const char *point, size_t pages_remaining)
{
    mapped_file *f = start();
    mapped_edit_batch b = {0};
    submit(&b, 256);
    injected = false;
    cut = point;
    cut_length = pages_remaining*stride;
    mapped_file_status status = mapped_file_execute_edit_batch(f, &b);
    cut = nullptr;
    CHECK(injected && !b.private_arena && f->staging.failed);
    if (!strcmp(point, "editing")) {
        CHECK(status == MAPPED_FILE_WRITE_UNCONFIRMED);
        verify(stage);
    } else {
        CHECK(status == MAPPED_FILE_FAULT);
        memset(expected, 7, bytes);
        verify(original);
    }
    CHECK(!mapped_file_close(f, true) && !unlink(original) && !unlink(stage));
}

static void large_copy(void)
{
    mapped_file *f = start();
    mapped_edit_batch b = {0};
    const size_t n = 16 * 1024 * 1024 + 37;
    uint8_t *data = malloc(n);
    CHECK(data);
    for (size_t i = 0; i < n; ++i) data[i] = (uint8_t)(i % 251);
    // Uneven cuts fall inside a single payload, then inside a shifted span.
    CHECK(!mapped_edit_batch_add_insert(&b, bytes, data, n));
    CHECK(!mapped_file_execute_edit_batch(f, &b));
    CHECK(!memcmp(f->cached.bytes + bytes, data, n));
    CHECK(!memcmp(f->cached.bytes, f->staging.view.bytes, n + bytes));
    CHECK(!mapped_edit_batch_add_erase(&b, 0, bytes));
    CHECK(!mapped_file_execute_edit_batch(f, &b));
    // Truncation deliberately retires the source mapping until the next scope.
    FILE *stream = fopen(original, "rb");
    CHECK(stream);
    for (size_t pos = 0; pos < n; pos += bytes) {
        size_t size = n - pos < bytes ? n - pos : bytes;
        CHECK(fread(scratch, 1, size, stream) == size);
        CHECK(!memcmp(scratch, data + pos, size));
    }
    CHECK(fgetc(stream) == EOF && !ferror(stream) && !fclose(stream));
    CHECK(!memcmp(f->staging.view.bytes, data, n));
    CHECK(!mapped_file_close(f, true) && !unlink(original));
    free(data);
}

static void planning_storage(void)
{
    mapped_file f = {0};
    mapped_edit_batch b = {0};
    write_plan plan = {0};

    // Simulate a maximum-size file without allocating it. Insertion can
    // overflow either at the payload itself or when placing the final tail.
    for (size_t at = 0; ; at = PTRDIFF_MAX) {
        CHECK(!mapped_edit_batch_add_insert(&b, at, "x", 1));
        CHECK(plan_edits(&f, b.private_arena, &plan, PTRDIFF_MAX) == MAPPED_FILE_INVALID_ARGUMENT);
        CHECK(!plan.count && !plan.size);
        mapped_edit_batch_clear(&b);
        if (at == PTRDIFF_MAX) break;
    }
    CHECK(!mapped_edit_batch_add_insert(&b, 0, "x", 1));
    CHECK(!mapped_edit_batch_add_erase(&b, 0, 1));
    CHECK(!plan_edits(&f, b.private_arena, &plan, PTRDIFF_MAX));
    CHECK(plan.size == PTRDIFF_MAX && plan.count == 1);
    CHECK(plan.pieces[0].dest == 0 && plan.pieces[0].count == 1 && *plan.pieces[0].payload == 'x');
    mapped_edit_batch_clear(&b);
    plan = (write_plan){0};

    // Two insertions shift the intervening bytes and the tail.
    CHECK(!mapped_edit_batch_add_insert(&b, 1, "x", 1));
    CHECK(!mapped_edit_batch_add_insert(&b, 3, "y", 1));
    CHECK(!plan_edits(&f, b.private_arena, &plan, 4));
    CHECK(!plan.allocation && plan.size == 6 && plan.count == 4);
    CHECK(f.plan_capacity == 5 * sizeof(write_piece));
    mapped_edit_batch_clear(&b);

    // The last retained overwrite plan and the first temporary plan must
    // both leave the file's reusable allocation available for the next edit.
    size_t limit = maximum_retained_plan_bytes / sizeof(write_piece);
    CHECK(!mapped_edit_batch_reserve(&b, limit + 1, limit + 1));
    for (size_t i = 0; i < limit; ++i)
        CHECK(!mapped_edit_batch_add_overwrite(&b, i, "x", 1));
    plan = (write_plan){0};
    CHECK(!plan_edits(&f, b.private_arena, &plan, limit + 1));
    CHECK(!plan.allocation && plan.count == limit && f.plan_capacity == limit * sizeof(write_piece));
    void *retained = f.plan_scratch;
    CHECK(!mapped_edit_batch_add_overwrite(&b, limit, "y", 1));
    plan = (write_plan){0};
    CHECK(!plan_edits(&f, b.private_arena, &plan, limit + 1));
    CHECK(plan.allocation && plan.count == limit + 1 && f.plan_scratch == retained);
    free(plan.allocation);
    plan = (write_plan){0};
    CHECK(plan_edits(&f, b.private_arena, &plan, limit) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(!plan.allocation && f.plan_scratch == retained);
    mapped_edit_batch_free(&b);
    free(f.plan_scratch);
}

int main(void)
{
    planning_storage();
    stride = native_page_size();
    bytes = 256*stride;
    expected = malloc(bytes);
    scratch = malloc(bytes);
    CHECK(stride && expected && scratch && !mapped_file_executor_set_single_instance());
    mapped_file *f = start();
    mapped_edit_batch b = {0};
    CHECK(mapped_edit_batch_reserve(nullptr, 1, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_edit_batch_reserve(&b, SIZE_MAX, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_edit_batch_add_erase(&b, 0, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_edit_batch(f, &b) == MAPPED_FILE_INVALID_ARGUMENT);
    reject_alloc = true;
    CHECK(mapped_edit_batch_reserve(&b, 2, 32) == MAPPED_FILE_OUT_OF_MEMORY);
    reject_alloc = false;
    mapped_edit_batch_clear(&b);
    CHECK(!mapped_edit_batch_reserve(&b, 0, 0));
    reuse_after_allocation_failure(f);
    refresh_collision(f, false);
    refresh_collision(f, true);
    submit(&b, 255);
    CHECK(!mapped_file_execute_edit_batch(f, &b) && !started);
    verify(original);
    verify(stage);
    submit(&b, 256);
    CHECK(!mapped_file_execute_edit_batch(f, &b) && started == write_workers - 1);
    verify(original);
    verify(stage);
    void *retained = f->plan_scratch;
    submit(&b, 256);
    CHECK(!mapped_file_execute_edit_batch(f, &b) && retained == f->plan_scratch);
    // Extend a populated batch, then force the general overlap planner.
    submit(&b, 256);
    CHECK(!mapped_edit_batch_reserve(&b, 2, 2));
    CHECK(!mapped_edit_batch_add_overwrite(&b, 1, "x", 1));
    CHECK(!mapped_edit_batch_add_overwrite(&b, 1, "y", 1));
    expected[1] = 'y';
    CHECK(!mapped_file_execute_edit_batch(f, &b));
    verify(original);
    verify(stage);
    // The index-based general plan now fits the retained budget at 8,192 edits.
    CHECK(!mapped_edit_batch_reserve(&b, 8192, 8192));
    for (size_t i = 0; i < 8192; ++i) {
        uint8_t value = (uint8_t)i;
        CHECK(!mapped_edit_batch_add_insert(&b, i % 2 ? 0 : bytes, &value, 1));
    }
    CHECK(!mapped_file_execute_edit_batch(f, &b));
    CHECK(f->plan_capacity == 8192 * (2 * sizeof(size_t) + 3 * sizeof(write_piece)) + sizeof(write_piece));
    for (size_t i = 0; i < 4096; ++i) {
        CHECK(f->cached.bytes[i] == (uint8_t)(2*i + 1));
        CHECK(f->cached.bytes[bytes+4096+i] == (uint8_t)(2*i));
    }
    CHECK(!memcmp(f->cached.bytes + 4096, expected, bytes));
    CHECK(!memcmp(f->cached.bytes, f->staging.view.bytes, bytes+8192));
    CHECK(!mapped_file_close(f, true) && !unlink(original));
    f = start();
    overwrite_and_restore_time(f);
    CHECK(mapped_file_close(f, true) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
    verify(original);
    --expected[77];
    verify(stage);
    CHECK(!unlink(stage) && !unlink(original));
    large_copy();
    run_fault("backup_building", 192);
    run_fault("editing", 192);
    run_fault("backup_building", 0);
    run_fault("editing", 0);
    CHECK(!mapped_file_executor_shutdown());
    free(scratch);
    free(expected);
    puts("PASS refresh, reserve, sorted and shuffled edits, worker and caller faults");
}
