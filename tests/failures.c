#ifdef __linux__
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#ifndef _WIN32
#define _FILE_OFFSET_BITS 64
#endif
#include "../mapped_file_io.h"
#include <errno.h>
#ifdef __APPLE__
#include <mach/vm_page_size.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <sys/file.h>
#include <fcntl.h>

#include "../mapped_file_io.c"
#endif
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)
static const char *test_lock_path;
static const char *mode, *phase, *source;
static size_t flushed;
static unsigned resizes, backup_resizes, copies, syncs, backup_syncs, moves[12];
static unsigned read_maps, read_calls;
typedef struct { size_t begin, length; } observed_range;
static size_t publications;
static observed_range backup_atomic, source_atomic;
static unsigned backup_stores, source_stores;
static unsigned start_failures, join_failures;
static observed_range flushes[16], writes[16];
static bool is(const char *name) { return !strcmp(mode, name); }
#ifdef _WIN32
static HANDLE pending_writer;
static OVERLAPPED pending_lock;

#endif

bool mapped_file_test_fail(const char *point, size_t offset, size_t n)
{
    if (!strcmp(point, "worker_start") && offset == 2 && (is("pool_retry") || is("pool_fatal"))) {
        ++start_failures;
        return true;
    }
    if (!strcmp(point, "worker_join") && is("pool_fatal")) {
        ++join_failures;
        return true;
    }
    if ((is("discard_error") || is("discard_error_keep")) &&
        (!strcmp(point, "backup_sync") || !strcmp(point, "discard_pending"))) return true;
    if (!strcmp(point, "read_map")) ++read_maps;
    if (!strcmp(point, "backup_atomic_store")) {
        ++backup_stores;
        backup_atomic = (observed_range){offset, n};
        if (is("atomic_order")) CHECK(!source_stores && !backup_syncs && !syncs);
    }
    if (!strcmp(point, "atomic_store")) {
        ++source_stores;
        source_atomic = (observed_range){offset, n};
        if (is("atomic_order")) CHECK(backup_stores == 1 && backup_syncs == 1 && !syncs);
    }
    if (!strcmp(point, "flush")) {
        if (flushed < sizeof flushes / sizeof *flushes) flushes[flushed] = (observed_range){offset, n};
        ++flushed;
    }
    if (!strcmp(point, "between_moves")) {
        if (publications < sizeof writes / sizeof *writes) writes[publications] = (observed_range){offset, n};
        ++publications;
    }
    if (!strcmp(point, "move") && is("work")) {
        CHECK(offset + n <= 12);
        for (size_t i = offset; i < offset + n; ++i) ++moves[i];
    }
    if (!strcmp(point, "backup_sync")) ++backup_syncs;
    if (!strcmp(point, "backup_resized")) ++backup_resizes;
    if (!strcmp(point, "descriptor_sync")) ++syncs;
    if (!strcmp(point, "copy") && offset == n) ++copies;
    if (!strcmp(point, "after_resize")) ++resizes;
    if (phase && !strcmp(phase, point)) {
        puts(phase);
        fflush(stdout);
        (void)getchar();
        exit(4);
    }
    if (is("copy") && !strcmp(point, "backup_piece")) _Exit(71);
    if (is("ready") && !strcmp(point, "ready")) _Exit(72);
    if (is("editing") && !strcmp(point, "editing")) _Exit(73);
    if (is("confirmed") && !strcmp(point, "source_synced")) _Exit(74);
#ifdef _WIN32
    if (pending_writer && !strcmp(point, "read_unlocked")) {
        DWORD done;
        CHECK(WaitForSingleObject(pending_lock.hEvent, 5000) == WAIT_OBJECT_0);
        CHECK(GetOverlappedResult(pending_writer, &pending_lock, &done, FALSE));
        CHECK(SetEndOfFile(pending_writer));
        CHECK(CloseHandle(pending_writer) && CloseHandle(pending_lock.hEvent));
        pending_writer = nullptr;
    }
    if (is("unwind") && !strcmp(point, "between_moves"))
        RaiseException(0xe0504321, 0, 0, nullptr);
#else
    if (is("swap_backup") && !strcmp(point, "ready")) {
        CHECK(!rename("inject.bak", "original.bak"));
        FILE *fp = fopen("inject.bak", "wbx");
        CHECK(fp && fputs("replacement", fp) >= 0 && !fclose(fp));
    }
    if (is("swap_source") && !strcmp(point, "descriptor_sync")) {
        CHECK(!rename(source, "old-source"));
        FILE *fp = fopen(source, "wbx");
        CHECK(fp && fputs("unrelated", fp) >= 0 && !fclose(fp));
    }
    if (is("during_copy") && !strcmp(point, "copy")) CHECK(!truncate(source, 1));
    if (is("atomic_store") && !strcmp(point, "atomic_store")) CHECK(!truncate(source, 0));
    if (is("backup_atomic_fault") && !strcmp(point, "backup_atomic_store"))
        CHECK(!truncate("inject.bak", 0));
    if (is("during_move") && !strcmp(point, "move")) CHECK(!truncate(source, 0));
    if (is("backup_fault") && !strcmp(point, "backup_building")) CHECK(!truncate("inject.bak", 0));
    if (is("backup_publish_fault") && !strcmp(point, "editing")) CHECK(!truncate("inject.bak", 0));
    if (is("fault_between_ranges") && publications == 1 && !strcmp(point, "between_moves"))
        CHECK(!truncate(source, (off_t)sysconf(_SC_PAGESIZE)));
    if (is("truncate") && !strcmp(point, "editing")) CHECK(!truncate(source, 0));
    if (is("external_writer_lock") && !strcmp(point, "ready")) {
        int fd = open(source, O_RDWR);
        CHECK(fd >= 0);
        struct flock probe = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        CHECK(fcntl(fd, F_OFD_SETLK, &probe) == -1 && (errno == EAGAIN || errno == EACCES));
        CHECK(!close(fd));
    }
#endif
    return (is("backup_sync") && !strcmp(point, "backup_sync")) ||
           (is("replace_error") && !strcmp(point, "backup_replace")) ||
           (is("backup_resize") && !strcmp(point, "backup_resize")) ||
           (is("before_resize") && !strcmp(point, "before_resize")) ||
           (is("after_resize") && !strcmp(point, "after_resize")) ||
           (is("source_unmap") && !strcmp(point, "source_unmap")) ||
           (is("source_unlock") && !strcmp(point, "source_unlock")) ||
           (is("backup_unlock") && !strcmp(point, "backup_unlock")) ||
           (is("descriptor_sync") && !strcmp(point, "descriptor_sync")) ||
           (is("copy_error") && !strcmp(point, "copy")) ||
           (is("dirsync_error") && !strcmp(point, "dirsync")) ||
           (is("flush_error") && flushed == 1 && !strcmp(point, "flush")) ||
           (is("second_flush") && flushed == 2 && !strcmp(point, "flush")) ||
           (is("plan_alloc") && !strcmp(point, "plan_alloc")) ||
           (is("publish_error") && publications == 1 && !strcmp(point, "between_moves")) ||
           (is("unlock_error") && !strcmp(point, "unlock")) ||
           (is("cleanup_error") && !strcmp(point, "cleanup"));
}

static void expect(const char *path, const char *data)
{
    FILE *fp = fopen(path, "rb");
    char buf[32];
    CHECK(fp && fread(buf, 1, sizeof buf, fp) == strlen(data) && !memcmp(buf, data, strlen(data)));
    CHECK(!fclose(fp));
}

static mapped_file_status inspect_read(const uint8_t *bytes, size_t n, const char *expected)
{
    ++read_calls;
    CHECK(n == strlen(expected));
    if (n) CHECK(bytes && !memcmp(bytes, expected, n));
    else CHECK(!bytes);
#ifdef _WIN32
    if (pending_writer) {
        CHECK(!LockFileEx(pending_writer, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &pending_lock));
        CHECK(GetLastError() == ERROR_IO_PENDING);
    }
#endif
    return is("reject_read") ? MAPPED_FILE_FAULT : MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(inspect_read, (const char *, expected));

static mapped_file_status read_expected(mapped_file *file, const char *expected, size_t retries)
{
    mapped_read_batch batch = {0};
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&batch, inspect_read, expected));
    return mapped_file_execute_read_batch(file, &batch, retries, 1);
}

static void lifetime(void)
{
    mode = "lifetime";
    source = "lifetime.bin";
    FILE *fp = fopen(source, "wbx");
    CHECK(fp && fputs("abcd", fp) >= 0 && !fclose(fp));
    mapped_file *f, *other;
    mapped_edit_batch edits = {0};
    CHECK(!mapped_file_open(&f, source, "lifetime.bak"));


    for (unsigned i = 0; i < 6; ++i) CHECK(!read_expected(f, "abcd", 0));
    // Counting native maps catches unmap/remap even if the OS reuses an address.
    CHECK(read_maps == 1 && read_calls == 6 && copies == 0);
    mode = "reject_read";
    CHECK(read_expected(f, "abcd", 4) == MAPPED_FILE_FAULT);
    CHECK(read_maps == 1 && read_calls == 7);
    CHECK(!fopen("lifetime.bak", "rb") && errno == ENOENT);
    mode = "lifetime";
    CHECK(!read_expected(f, "abcd", 0) && read_maps == 2 && read_calls == 8);
    CHECK(!mapped_file_refresh(f));
    CHECK(!read_expected(f, "abcd", 0) && read_maps == 3);
    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "A", 1));
#ifdef _WIN32
    unsigned after_atomic = 4, after_insert = 5, after_regrow = 6;
#else
    unsigned after_atomic = 3, after_insert = 3, after_regrow = 3;
#endif
    CHECK(!read_expected(f, "Abcd", 0) && !read_expected(f, "Abcd", 0) && read_maps == after_atomic);
    CHECK(!mapped_edit_batch_add_insert(&edits, 4, "EF", 2) && !mapped_file_execute_edit_batch(f, &edits));
    CHECK(!read_expected(f, "AbcdEF", 0) && read_maps == after_insert);

    // Another object must be able to shrink a file with an idle reader.
    CHECK(!mapped_file_open(&other, source, "mfio-unused.bak"));
    mapped_edit_batch_clear(&edits);
    CHECK(!mapped_edit_batch_add_erase(&edits, 0, 6) && !mapped_file_execute_edit_batch(other, &edits));
    mapped_file_close(other, true);
    unsigned before = read_calls;
    CHECK(!read_expected(f, "", 0) && read_maps == after_insert && read_calls == before + 1);
    mapped_edit_batch_clear(&edits);
    CHECK(!mapped_edit_batch_add_insert(&edits, 0, "new", 3));
    CHECK(mapped_file_execute_edit_batch(f, &edits) == MAPPED_FILE_CHANGED);
    CHECK(!mapped_file_refresh(f));
    CHECK(!mapped_edit_batch_add_insert(&edits, 0, "new", 3) && !mapped_file_execute_edit_batch(f, &edits));
    CHECK(!read_expected(f, "new", 0) && !read_expected(f, "new", 0) && read_maps == after_regrow);
#ifdef _WIN32
    // An outstanding writable handle precludes a safe idle view. A normal
    // read must still work and the external writer must be able to truncate.
    HANDLE writer = CreateFileA(source, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    CHECK(writer != INVALID_HANDLE_VALUE);
    CHECK(!read_expected(f, "new", 0) && !read_expected(f, "new", 0) && read_maps == 8);
    // Queue an exclusive lock while the shared read is active. The test hook
    // runs the waiting writer immediately upon unlock, before any later cleanup.
    pending_lock.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(pending_lock.hEvent);
    pending_writer = writer;
    CHECK(!read_expected(f, "new", 0) && !pending_writer);
    CHECK(!read_expected(f, "", 0));
    CHECK(mapped_file_close(f, true) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
    expect("lifetime.bak", "new");
    CHECK(!remove("lifetime.bak"));
#else
    CHECK(!mapped_file_close(f, true));
#endif
    mapped_edit_batch_free(&edits);
    CHECK(!remove(source));
    puts("PASS read mapping reuse, fresh backups, retirement, resize and second writer");
}


static mapped_file_status inject_pair(mapped_file *file)
{
    mapped_edit_batch batch = {0};
    CHECK(!mapped_edit_batch_add_overwrite(&batch, 0, "1", 1));
    CHECK(!mapped_edit_batch_add_overwrite(&batch, 6, "2", 1));
    return mapped_file_execute_edit_batch(file, &batch);
}

static void seed(const char *path, const char *bytes)
{
    FILE *fp = fopen(path, "wbx");
    CHECK(fp && fputs(bytes, fp) >= 0 && !fclose(fp));
}

static void reset_trace(mapped_edit_batch *b);

static void inject(void)
{
    source = "inject.bin";
    const char *saved = "inject.bak";
    const char *replacement_errors[] = {
        "backup_resize", "copy_error", "flush_error", "backup_sync", "replace_error"
    };
    for (size_t i = 0; i < sizeof replacement_errors / sizeof *replacement_errors; ++i) {
        seed(source, "abcdefgh");
        seed(saved, "previous save");
        mapped_file *candidate;
        CHECK(!mapped_file_open(&candidate, source, saved));
        mode = replacement_errors[i];
        reset_trace(nullptr);
        CHECK(inject_pair(candidate) == MAPPED_FILE_BACKUP_FAILED);
        expect(saved, "previous save");
        CHECK(!mapped_file_close(candidate, true));
        expect(source, "abcdefgh");
        expect(saved, "previous save");
        CHECK(!remove(saved) && !remove(source));
    }
    // Accepting a different source cannot make the previous recovery
    // image disposable before the first successful save to that source.
    seed(source, "abcdefgh");
    mapped_file *replaced;
    CHECK(!mapped_file_open(&replaced, source, saved));
    mode = "normal";
    CHECK(!inject_pair(replaced));
    CHECK(!rename(source, "previous-source"));
    seed(source, "ABCDEFGH");
    CHECK(!mapped_file_refresh(replaced));
    mode = "backup_sync";
    CHECK(inject_pair(replaced) == MAPPED_FILE_BACKUP_FAILED);
    CHECK(!mapped_file_close(replaced, true));
    expect(source, "ABCDEFGH");
    expect(saved, "1bcdef2h");
    CHECK(!remove(saved) && !remove(source) && !remove("previous-source"));

    const struct {
        const char *mode, *source_after, *backup_after;
        mapped_file_status result;
    } cases[] = {
        {"backup_resize", "abcdefgh", "", MAPPED_FILE_BACKUP_FAILED},
        {"copy_error", "abcdefgh", "1bcdef2h", MAPPED_FILE_BACKUP_FAILED},
        {"backup_sync", "abcdefgh", "1bcdef2h", MAPPED_FILE_BACKUP_FAILED},
        {"flush_error", "abcdefgh", "1bcdef2h", MAPPED_FILE_BACKUP_FAILED},
        {"second_flush", "1bcdef2h", "1bcdef2h", MAPPED_FILE_WRITE_UNCONFIRMED},
        {"descriptor_sync", "1bcdef2h", "1bcdef2h", MAPPED_FILE_WRITE_UNCONFIRMED},
        {"publish_error", "1bcdefgh", "1bcdef2h", MAPPED_FILE_PARTIAL_WRITE},
        {"backup_unlock", "1bcdef2h", "1bcdef2h", MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED},
        {"source_unlock", "1bcdef2h", "1bcdef2h", MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED},
#ifndef _WIN32
        {"unlock_error", "1bcdef2h", "1bcdef2h", MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED},
        {"dirsync_error", "abcdefgh", "1bcdef2h", MAPPED_FILE_BACKUP_FAILED},
        {"during_copy", "a", "1bcdef2h", MAPPED_FILE_CHANGED},
        {"backup_fault", "abcdefgh", "", MAPPED_FILE_FAULT},
        {"backup_publish_fault", "abcdefgh", "", MAPPED_FILE_WRITE_UNCONFIRMED},
        {"swap_backup", "abcdefgh", "replacement", MAPPED_FILE_BACKUP_FAILED},
        {"swap_source", "unrelated", "1bcdef2h", MAPPED_FILE_WRITE_UNCONFIRMED},
#endif
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        seed(source, "abcdefgh");
        mapped_file *f;
        CHECK(!mapped_file_open(&f, source, saved));
        mode = cases[i].mode;
        reset_trace(nullptr);
        CHECK(inject_pair(f) == cases[i].result);
        CHECK(inject_pair(f) == MAPPED_FILE_INVALID_STATE);
        CHECK(!mapped_file_refresh(f));
        CHECK(inject_pair(f) == MAPPED_FILE_INVALID_STATE);
        CHECK(!mapped_file_close(f, true));
        expect(source, cases[i].source_after);
        expect(saved, cases[i].backup_after);
        if (is("swap_source")) {
            expect("old-source", "1bcdef2h");
            CHECK(!remove("old-source"));
        }
        if (is("swap_backup")) {
            expect("original.bak", "1bcdef2h");
            CHECK(!remove("original.bak"));
        }
        CHECK(!remove(saved) && !remove(source));
    }

    seed(source, "abcdefgh");
    mapped_file *f;
    CHECK(!mapped_file_open(&f, source, saved));
#ifdef _WIN32
    mode = "unwind";
    __try {
        (void)inject_pair(f);
        CHECK(false);
    } __except (GetExceptionCode() == 0xe0504321 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        CHECK(inject_pair(f) == MAPPED_FILE_INVALID_STATE);
    }
    CHECK(!mapped_file_close(f, true));
    expect(saved, "1bcdef2h");
#else
    mode = "external_writer_lock";
    int dir = open(".", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0 && !flock(dir, LOCK_EX | LOCK_NB));
    CHECK(!inject_pair(f) && !close(dir));
    mode = "cleanup_error";
    CHECK(mapped_file_close(f, true) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
    expect(saved, "1bcdef2h");
#endif
    CHECK(!remove(saved) && !remove(source));

    seed(source, "abcdefghijklmnop");
    CHECK(!mapped_file_open(&f, source, saved));
    mode = "atomic_order";
    reset_trace(nullptr);
    CHECK(!mapped_file_execute_atomic_overwrite(f, 5, "XY", 2));
    CHECK(backup_stores == 1 && source_stores == 1);
    CHECK(backup_atomic.begin == 4 && backup_atomic.length == 4);
    CHECK(source_atomic.begin == 4 && source_atomic.length == 4);
    expect(source, "abcdeXYhijklmnop");
    expect(saved, "abcdeXYhijklmnop");
    reset_trace(nullptr);
    CHECK(!mapped_file_execute_atomic_overwrite(f, 11, "RST", 3));
    CHECK(backup_stores == 1 && source_stores == 1);
    CHECK(backup_atomic.begin == 8 && backup_atomic.length == 8);
    CHECK(source_atomic.begin == 8 && source_atomic.length == 8);
    expect(source, "abcdeXYhijkRSTop");
    expect(saved, "abcdeXYhijkRSTop");
    CHECK(!mapped_file_close(f, true) && !remove(source));

#ifndef _WIN32
    for (unsigned warm = 0; warm < 2; ++warm) {
        seed(source, "abcdefgh");
        CHECK(!mapped_file_open(&f, source, saved));
        mode = "normal";
        if (warm) CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "Z", 1));
        mode = "backup_atomic_fault";
        reset_trace(nullptr);
        CHECK(mapped_file_execute_atomic_overwrite(f, 3, "XY", 2) == MAPPED_FILE_FAULT);
        CHECK(backup_stores == 1 && source_stores == 0 && !syncs && !backup_syncs);
        CHECK(!mapped_file_close(f, true));
        expect(source, warm ? "Zbcdefgh" : "abcdefgh");
        expect(saved, "");
        CHECK(!remove(saved) && !remove(source));
    }

    for (size_t width = 4; width <= 8; width *= 2) {
        seed(source, "abcdefgh");
        CHECK(!mapped_file_open(&f, source, saved));
        mode = "atomic_store";
        CHECK(mapped_file_execute_atomic_overwrite(f, 0, "ABCDEFGH", width) == MAPPED_FILE_WRITE_UNCONFIRMED);
        CHECK(!mapped_file_close(f, true));
        expect(source, "");
        expect(saved, width == 4 ? "ABCDefgh" : "ABCDEFGH");
        CHECK(!remove(saved) && !remove(source));
    }
    seed(source, "abcdefghi");
    CHECK(!mapped_file_open(&f, source, saved));
    mapped_edit_batch b = {0};
    CHECK(!mapped_edit_batch_add_erase(&b, 0, 1));
    mode = "during_move";
    CHECK(mapped_file_execute_edit_batch(f, &b) == MAPPED_FILE_CHANGED);
    CHECK(!mapped_file_close(f, true));
    expect(source, "");
    CHECK(!remove(saved) && !remove(source));
#endif
    puts("PASS injected staging, publication, locking and close failures");
}

static void reset_trace(mapped_edit_batch *b)
{
    mapped_edit_batch_clear(b);
    flushed = publications = 0;
    resizes = backup_resizes = syncs = copies = backup_syncs = 0;
    backup_stores = source_stores = 0;
    memset(moves, 0, sizeof moves);
}

static void work(void)
{
    const char *input = "ABCDEFGHIJKL";
    const char *outputs[] = {"ABxyzCDpqGHJKL", "AFGpqJKL", "AxyBCmIJKLuv", "ABpqrFGHIJKL", "ABxyzCDEIJKL"};
    mode = "work";
    mapped_edit_batch b = {0};

    for (size_t t = 0; t < sizeof outputs / sizeof *outputs; ++t) {
        for (unsigned retained = 0; retained <= 1; ++retained) {
            seed("work.bin", input);
            mapped_file *f;
            CHECK(!mapped_file_open(&f, "work.bin", "work.bak"));
            if (retained) CHECK(!mapped_file_execute_atomic_overwrite(f, 0, input, 1));
            reset_trace(&b);
            if (!t) {
                CHECK(!mapped_edit_batch_add_insert(&b, 2, "xy", 2));
                CHECK(!mapped_edit_batch_add_insert(&b, 2, "z", 1));
                CHECK(!mapped_edit_batch_add_overwrite(&b, 4, "pq", 2));
                CHECK(!mapped_edit_batch_add_erase(&b, 8, 1));
            } else if (t == 1) {
                CHECK(!mapped_edit_batch_add_erase(&b, 1, 3));
                CHECK(!mapped_edit_batch_add_erase(&b, 3, 2));
                CHECK(!mapped_edit_batch_add_overwrite(&b, 7, "pq", 2));
            } else if (t == 2) {
                CHECK(!mapped_edit_batch_add_insert(&b, 1, "xy", 2));
                CHECK(!mapped_edit_batch_add_erase(&b, 4, 4));
                CHECK(!mapped_edit_batch_add_insert(&b, 12, "uv", 2));
                CHECK(!mapped_edit_batch_add_overwrite(&b, 3, "mn", 2));
                CHECK(!mapped_edit_batch_add_overwrite(&b, 4, "q", 1));
            } else if (t == 3) {
                CHECK(!mapped_edit_batch_add_overwrite(&b, 2, "pxx", 3));
                CHECK(!mapped_edit_batch_add_overwrite(&b, 3, "qr", 2));
            } else {
                CHECK(!mapped_edit_batch_add_insert(&b, 2, "xyz", 3));
                CHECK(!mapped_edit_batch_add_erase(&b, 5, 3));
            }
            CHECK(!mapped_file_execute_edit_batch(f, &b));
            if (t == 3) CHECK(publications == 1 && writes[0].begin == 2 && writes[0].length == 3);
            CHECK(copies == 1 && backup_syncs == 1 && syncs == 1 && flushed == 2);
            CHECK(resizes == (unsigned)(strlen(outputs[t]) != 12));
            CHECK(backup_resizes == (unsigned)(!retained || strlen(outputs[t]) != 12));
            expect("work.bin", outputs[t]);
            expect("work.bak", outputs[t]);
            for (size_t i = 0; i < 12; ++i) {
                const char *at = strchr(outputs[t], input[i]);
                CHECK(moves[i] == (unsigned)(at && (size_t)(at - outputs[t]) != i));
            }
            CHECK(!mapped_file_close(f, true));
            CHECK(!remove("work.bin"));
            CHECK(!fopen("work.bak", "rb") && errno == ENOENT);
        }
    }
    mapped_edit_batch_free(&b);
    puts("PASS displaced byte counts, coalescing and fresh or retained resize");
}

static void verify_bytes(const char *name, const uint8_t *bytes, size_t size)
{
    uint8_t *observed = malloc(size);
    FILE *fp = fopen(name, "rb");
    CHECK(observed && fp && fread(observed, 1, size, fp) == size);
    CHECK(fgetc(fp) == EOF && !ferror(fp) && !fclose(fp));
    CHECK(!memcmp(bytes, observed, size));
    free(observed);
}

static void write_pool(void)
{
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    size_t page = info.dwPageSize;
#else
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
#endif
    const size_t pages = 256, size = pages * page;
    uint8_t *model = calloc(size, 1);
    source = "write-pool.bin";
    const char *saved = "write-pool.bak";
    FILE *fp = fopen(source, "wbx");
    CHECK(model && fp && fwrite(model, 1, size, fp) == size && !fclose(fp));
    mapped_file *f;
    CHECK(!mapped_file_open(&f, source, saved));
    mapped_edit_batch batch = {.reuse = true};
    for (unsigned fatal = 0; fatal < 2; ++fatal) {
        mode = fatal ? "pool_fatal" : "pool_retry";
        reset_trace(&batch);
        for (size_t i = 0; i < pages; ++i)
            CHECK(!mapped_edit_batch_add_overwrite(&batch, i * page, fatal ? "Y" : "X", 1));
        mapped_file_status status = mapped_file_execute_edit_batch(f, &batch);
        CHECK(start_failures == fatal + 1 && join_failures == fatal);
        CHECK(!mapped_edit_batch_size(&batch) && batch.private_arena);
        if (fatal) {
            CHECK(status == MAPPED_FILE_INVALID_STATE && !copies && !backup_syncs && !syncs);
            CHECK(mapped_file_execute_atomic_overwrite(f, 0, "!", 1) == MAPPED_FILE_INVALID_STATE);
        } else {
            CHECK(!status && backup_syncs == 1 && syncs == 1);
            for (size_t i = 0; i < pages; ++i) model[i * page] = 'X';
        }
        verify_bytes(source, model, size);
        verify_bytes(saved, model, size);
    }
    mapped_edit_batch_free(&batch);
    CHECK(!mapped_file_close(f, false));
    CHECK(mapped_file_executor_shutdown() == MAPPED_FILE_INVALID_STATE);
    CHECK(!remove(source) && !remove(saved));
    free(model);
    puts("PASS serial write fallback and failed worker retirement");
}

static void publication_states(void)
{
    source = "states.bin";
    const char *saved = "states.bak";
    struct {
        const char *mode;
        bool grow;
        mapped_file_status status;
        const char *expected;
        size_t size;
    } const cases[] = {
        {"before_resize", true, MAPPED_FILE_IO_ERROR, "abcdefgh", 8},
        {"after_resize", true, MAPPED_FILE_PARTIAL_WRITE, "abcdefgh\0", 9},
        {"publish_error", true, MAPPED_FILE_WRITE_UNCONFIRMED, "Xabcdefgh", 9},
        {"before_resize", false, MAPPED_FILE_PARTIAL_WRITE, "acdefghh", 8},
        {"after_resize", false, MAPPED_FILE_WRITE_UNCONFIRMED, "acdefgh", 7},
#ifdef _WIN32
        {"source_unmap", true, MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED, "Xabcdefgh", 9},
        {"source_unlock", true, MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED, "Xabcdefgh", 9},
#endif
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        FILE *fp = fopen(source, "wbx");
        CHECK(fp && fputs("abcdefgh", fp) >= 0 && !fclose(fp));
        mapped_file *f;
        mapped_edit_batch b = {0};
        CHECK(!mapped_file_open(&f, source, saved));

        publications = 0;
        if (cases[i].grow) CHECK(!mapped_edit_batch_add_insert(&b, 0, "X", 1));
        else CHECK(!mapped_edit_batch_add_erase(&b, 1, 1));
        mode = cases[i].mode;
        CHECK(mapped_file_execute_edit_batch(f, &b) == cases[i].status);
#ifdef _WIN32
        CHECK(GetLastError() == ERROR_WRITE_FAULT);
#else
        CHECK(errno == EIO);
#endif
        CHECK(!mapped_edit_batch_add_overwrite(&b, 0, "!", 1));
        CHECK(mapped_file_execute_edit_batch(f, &b) == MAPPED_FILE_INVALID_STATE);
        verify_bytes(source, (const uint8_t *)cases[i].expected, cases[i].size);
        expect(saved, cases[i].grow ? "Xabcdefgh" : "acdefgh");
        CHECK(!mapped_file_close(f, true));
        expect(saved, cases[i].grow ? "Xabcdefgh" : "acdefgh");
        CHECK(!remove(saved));
        CHECK(!mapped_file_open(&f, source, saved));
        mode = "normal";
        CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "!", 1));
        mapped_edit_batch_free(&b);
        CHECK(!mapped_file_close(f, true));
        CHECK(!remove(source));
    }
    puts("PASS source bytes, sizes, backups and refresh for each publication outcome");
}

static void ranges(void)
{
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    size_t page = info.dwPageSize;
#else
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
#endif
    size_t size = 10 * page + 13;
    source = "ranges.bin";
    uint8_t *model = calloc(size, 1);
    CHECK(model);
    FILE *fp = fopen(source, "wbx");
    CHECK(fp && fwrite(model, 1, size, fp) == size && !fclose(fp));
    mapped_file *f;
    mapped_edit_batch b = {0};
    CHECK(!mapped_file_open(&f, source, "ranges.bak"));

    mode = "normal";
    reset_trace(&b);
    CHECK(!mapped_edit_batch_add_overwrite(&b, 2 * page, "a", 1));
    CHECK(!mapped_edit_batch_add_overwrite(&b, 0, "b", 1));
    CHECK(!mapped_edit_batch_add_overwrite(&b, page - 1, "cd", 2));
    CHECK(!mapped_edit_batch_add_overwrite(&b, size - 1, "e", 1));
    CHECK(!mapped_edit_batch_add_overwrite(&b, page, "xy", 2));
    CHECK(!mapped_file_execute_edit_batch(f, &b));
    CHECK(copies == 1 && flushed == 2 && syncs == 1 && !resizes && backup_resizes == 1);
    CHECK(flushes[0].begin == 0 && flushes[0].length == size);
    CHECK(flushes[1].begin == 0 && flushes[1].length == size);
    CHECK(publications == 4);
    CHECK(writes[0].begin == 0 && writes[0].length == 1);
    CHECK(writes[1].begin == page - 1 && writes[1].length == 3);
    CHECK(writes[2].begin == 2 * page && writes[2].length == 1);
    CHECK(writes[3].begin == size - 1 && writes[3].length == 1);
    model[0] = 'b';
    memcpy(model + page - 1, "cxy", 3);
    model[2 * page] = 'a';
    model[size - 1] = 'e';
    verify_bytes(source, model, size);
    reset_trace(&b);
    CHECK(!mapped_edit_batch_add_overwrite(&b, page + 1, "D", 1));
    CHECK(!mapped_edit_batch_add_overwrite(&b, 7 * page + 2, "E", 1));
    CHECK(!mapped_file_execute_edit_batch(f, &b) && syncs == 1 && backup_syncs == 1);
    CHECK(!resizes && !backup_resizes && publications == 2 && flushed == 2);
    CHECK(flushes[0].begin == page && flushes[0].length == 7 * page);
    CHECK(flushes[1].begin == page && flushes[1].length == 7 * page);
    model[page + 1] = 'D';
    model[7 * page + 2] = 'E';
    verify_bytes(source, model, size);
    verify_bytes("ranges.bak", model, size);

    reset_trace(&b);
    CHECK(!mapped_edit_batch_add_overwrite(&b, size - 1, "invalid", 7));
    CHECK(mapped_file_execute_edit_batch(f, &b) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(!flushed && !publications && !backup_syncs);
    mode = "plan_alloc";
    CHECK(!mapped_edit_batch_add_overwrite(&b, 0, "x", 1));
    CHECK(mapped_file_execute_edit_batch(f, &b) == MAPPED_FILE_OUT_OF_MEMORY);
    CHECK(!flushed && !publications && !backup_syncs);
    verify_bytes(source, model, size);
    verify_bytes("ranges.bak", model, size);

#ifndef _WIN32
    reset_trace(&b);
    mode = "fault_between_ranges";
    size_t fault_at = 2 * page;
#ifdef __APPLE__
    // After truncation, hit a different kernel page even under Rosetta.
    if (fault_at < vm_kernel_page_size) fault_at = vm_kernel_page_size;
#endif
    CHECK(fault_at < size);
    CHECK(!mapped_edit_batch_add_overwrite(&b, 0, "X", 1));
    CHECK(!mapped_edit_batch_add_overwrite(&b, fault_at, "Y", 1));
    CHECK(mapped_file_execute_edit_batch(f, &b) == MAPPED_FILE_WRITE_UNCONFIRMED);
    CHECK(flushed == 1 && publications == 1 && syncs == 0 && backup_syncs == 1);
    model[0] = 'X';
    model[fault_at] = 'Y';
    verify_bytes(source, model, page);
    CHECK(!mapped_file_close(f, true));
    verify_bytes("ranges.bak", model, size);
    CHECK(!remove("ranges.bak"));
#else
    CHECK(!mapped_file_close(f, true));
#endif
    mapped_edit_batch_free(&b);
    CHECK(!remove(source));
    free(model);
    puts("PASS coalesced publication and encompassing flush bounds");
}


int main(int argc, char **argv)
{
    test_lock_path = getenv("MFIO_SIGNAL_LOCK_PATH");
    CHECK(test_lock_path ? !mapped_file_executor_set_lock_path(test_lock_path) : !mapped_file_executor_set_single_instance());
    if (argc == 1) {
        inject();
        publication_states();
        CHECK(!mapped_file_executor_shutdown());
        return 0;
    }
    if (argc == 2) {
        if (!strcmp(argv[1], "write_pool")) { write_pool(); return 0; }
        if (!strcmp(argv[1], "lifetime")) lifetime();
        else if (!strcmp(argv[1], "ranges")) ranges();
        else { CHECK(!strcmp(argv[1], "work")); work(); }
        CHECK(!mapped_file_executor_shutdown());
        return 0;
    }
    CHECK(argc == 3 || argc == 4);
    mode = argv[1];
    if (argc == 4) phase = argv[2];
    source = argv[argc - 1];
    mapped_file *f;
    mapped_edit_batch b = {0};
    CHECK(!mapped_file_open(&f, source, "saved.bin"));

    if (phase) {
        CHECK(!mapped_edit_batch_add_insert(&b, 2, "X", 1));
        CHECK(!mapped_edit_batch_add_insert(&b, 5, "Y", 1));
    } else if (is("--full-grow")) {
        static uint8_t bytes[256 * 1024];
        CHECK(!mapped_edit_batch_add_insert(&b, 0, bytes, sizeof bytes));
    } else if (is("--reuse")) {
        CHECK(!mapped_edit_batch_add_overwrite(&b, 0, "!", 1));
    } else {
        CHECK(!mapped_edit_batch_add_overwrite(&b, 0, "B", 1));
        CHECK(!mapped_edit_batch_add_erase(&b, 1, 1));
    }
    mapped_file_status status = mapped_file_execute_edit_batch(f, &b);
    if (is("discard_error") || is("discard_error_keep")) {
        CHECK(status == MAPPED_FILE_BACKUP_FAILED);
        CHECK(!mapped_file_refresh(f));
        CHECK(mapped_file_execute_atomic_overwrite(f, 0, "!", 1) == MAPPED_FILE_INVALID_STATE);
        CHECK(mapped_file_close(f, is("discard_error")) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
        CHECK(!mapped_file_executor_shutdown());
        return 0;
    }
    if (is("copy_error") || is("backup_sync") || is("replace_error") ||
        is("collision") || is("dirsync_error") || is("--full-backup")) {
        CHECK(status == MAPPED_FILE_BACKUP_FAILED || (is("--full-backup") && status == MAPPED_FILE_FAULT));
        puts("unchanged");
    } else if (is("--full-grow")) {
        CHECK(status == MAPPED_FILE_WRITE_UNCONFIRMED || status == MAPPED_FILE_PARTIAL_WRITE);
        CHECK(!mapped_edit_batch_add_overwrite(&b, 0, "!", 1));
        CHECK(mapped_file_execute_edit_batch(f, &b) == MAPPED_FILE_INVALID_STATE);
        puts("unconfirmed");
    } else CHECK(!status);
    mapped_edit_batch_free(&b);
    mapped_file_close(f, true);
    CHECK(!mapped_file_executor_shutdown());
}
