#include "../mapped_file_io.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <share.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static FILE *open_test_file(const char *path, const char *mode)
{
#ifdef _WIN32
    // Readback can run while the mapping pool holds a writable handle.
    FILE *file = _fsopen(path, mode, _SH_DENYNO);
#else
    FILE *file = fopen(path, mode);
#endif
    CHECK(file != nullptr);
    return file;
}

static void check_stream(FILE *f, const char *expected)
{
    char bytes[12];
    CHECK(fread(bytes, 1, sizeof bytes, f) == sizeof bytes);
    CHECK(fgetc(f) == EOF && !ferror(f) && fclose(f) == 0);
    CHECK(memcmp(bytes, expected, sizeof bytes) == 0);
}

static void check_bytes(const char *path, const char *expected)
{
    check_stream(open_test_file(path, "rb"), expected);
}

static unsigned flushes;
static bool fail_flush, fail_resize, fail_remap;
static unsigned resizes;
static const char *commit_stop;
static unsigned move_count;

static void pause_commit(const char *phase)
{
    if (commit_stop && strcmp(commit_stop, phase) == 0) {
        puts(phase);
        fflush(stdout);
        // The parent keeps stdin open and kills this process at the checkpoint.
        (void)getchar();
        abort();
    }
}
static const char *replace_after_flush;
static char replacement[96];
#ifdef _WIN32
static char original[96];
#endif

#ifdef _WIN32
enum { test_io_error = ERROR_WRITE_FAULT };
#else
enum { test_io_error = EIO };
#endif

static void set_test_error(uint32_t value)
{
#ifdef _WIN32
    SetLastError(value);
#else
    errno = (int)value;
#endif
}

static uint32_t get_test_error(void)
{
#ifdef _WIN32
    return GetLastError();
#else
    return (uint32_t)errno;
#endif
}

static mapped_file_status caller_io_error(void)
{
    set_test_error(123);
    return MAPPED_FILE_IO_ERROR;
}

static size_t test_page_size(void)
{
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
#else
    long size = sysconf(_SC_PAGESIZE);
    CHECK(size > 0);
    return (size_t)size;
#endif
}

uint32_t mapped_file_test_flush_error(void)
{
    pause_commit("before_flush");
    ++flushes;
    return fail_flush ? test_io_error : 0;
}

void mapped_file_test_after_flush(void)
{
    if (replace_after_flush) {
#ifdef _WIN32
        // The Windows CRT requires the destination of rename to be vacant.
        CHECK(rename(replace_after_flush, original) == 0);
#endif
        CHECK(rename(replacement, replace_after_flush) == 0);
        replace_after_flush = nullptr;
    }
}

uint32_t mapped_file_test_resize_error(void)
{
    return fail_resize ? test_io_error : 0;
}

uint32_t mapped_file_test_remap_error(void)
{
    pause_commit("after_resize");
    return fail_remap ? test_io_error : 0;
}

void mapped_file_test_source_resize(void) { ++resizes; }

static const char batch_input[] = "ABCDEFGHIJKL";
static const char *batch_expected;
static bool moved[sizeof batch_input - 1];
static unsigned backups_created;

void mapped_file_test_backup_created(void)
{
    if (batch_expected) ++backups_created;
}

void mapped_file_test_move(size_t source, size_t dest, size_t count)
{
    if (commit_stop && ++move_count == 2) pause_commit("between_moves");
    if (!batch_expected) return;
    CHECK(source < sizeof moved / sizeof moved[0] && count <= sizeof batch_input - 1 - source);
    CHECK(dest <= strlen(batch_expected) && count <= strlen(batch_expected) - dest);
    for (size_t i = 0; i < count; ++i) {
        CHECK(!moved[source + i] && source != dest);
        CHECK(batch_input[source + i] == batch_expected[dest + i]);
        moved[source + i] = true;
    }
}

static void check_batch_work(const char *prefix)
{
    const char *outputs[] = {"ABxyzCDpqGHJKL", "AFGpqJKL", "AxyBCmIJKLuv", "ABpqrFGHIJKL"};
    for (unsigned test = 0; test < sizeof outputs / sizeof outputs[0]; ++test) {
        for (unsigned with_backup = 0; with_backup <= 1; ++with_backup) {
            char path[88], backup[96];
            snprintf(path, sizeof path, "%s-%u-%u", prefix, test, with_backup);
            snprintf(backup, sizeof backup, "%s-backup", path);
            FILE *f = open_test_file(path, "wbx");
            CHECK(fputs(batch_input, f) >= 0 && fclose(f) == 0);
            batch_expected = outputs[test];
            memset(moved, 0, sizeof moved);
            backups_created = resizes = 0;
            mapped_file_status status;
            MAPPED_FILE_WRITE(path, status, with_backup ? backup : nullptr) {
                CHECK(backups_created == with_backup && !resizes);
                switch (test) {
                case 0:
                    mapped_file_insert(2, "xy", 2);
                    mapped_file_insert(2, "z", 1);
                    mapped_file_overwrite(4, "pq", 2);
                    mapped_file_erase(8, 1);
                    break;
                case 1:
                    mapped_file_erase(1, 3);
                    mapped_file_erase(3, 2);
                    mapped_file_overwrite(7, "pq", 2);
                    break;
                case 2:
                    mapped_file_insert(1, "xy", 2);
                    mapped_file_erase(4, 4);
                    mapped_file_insert(12, "uv", 2);
                    mapped_file_overwrite(3, "mn", 2);
                    mapped_file_overwrite(4, "q", 1);
                    continue;  // Leaving the write body this way still commits.
                default:
                    mapped_file_overwrite(2, "pxx", 3);
                    mapped_file_overwrite(3, "qr", 2);
                }
                CHECK(!resizes);
            } END_WRITE;
            CHECK(status == MAPPED_FILE_OK && backups_created == with_backup);
            CHECK(resizes == (strlen(batch_expected) != sizeof batch_input - 1));
            f = open_test_file(path, "rb");
            for (size_t i = 0; batch_expected[i]; ++i) CHECK(fgetc(f) == batch_expected[i]);
            CHECK(fgetc(f) == EOF && !ferror(f) && fclose(f) == 0);
            for (size_t i = 0; i < sizeof batch_input - 1; ++i) {
                const char *final = strchr(batch_expected, batch_input[i]);
                CHECK(moved[i] == (final && (size_t)(final - batch_expected) != i));
            }
            batch_expected = nullptr;
            if (with_backup) {
                check_bytes(backup, batch_input);
                CHECK(remove(backup) == 0);
            }
            CHECK(remove(path) == 0);
        }
    }
}

static void check_exit_native_error(const char *path)
{
    mapped_file_status status;
    MAPPED_FILE_READ(path, bytes, size, 0, status) {
        EXIT(caller_io_error());
    } ON_ERROR {
        CHECK(status == MAPPED_FILE_IO_ERROR && get_test_error() == 123);
        set_test_error(789);
    }
    CHECK(status == MAPPED_FILE_IO_ERROR && get_test_error() == 123);
}

static mapped_file_status finish_inside_write(const char *path)
{
    mapped_file_status status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, status) {
        CHECK(mapped_file_overwrite(0, "E", 1) == MAPPED_FILE_OK);
        break;
    } END_WRITE;
    return status;
}

static void check_replaced_after_flush(const char *path)
{
#ifdef _WIN32
    snprintf(original, sizeof original, "%s-original", path);
#else
    FILE *before_replace = open_test_file(path, "rb");
#endif
    snprintf(replacement, sizeof replacement, "%s-new", path);
    FILE *f = open_test_file(replacement, "wbx");
    CHECK(fwrite("abcdefghijkl", 1, 12, f) == 12 && fclose(f) == 0);
    replace_after_flush = path;
    CHECK(mapped_file_atomic_overwrite(path, 0, "SAVE", 4) == MAPPED_FILE_WRITE_UNCONFIRMED);
    CHECK(replace_after_flush == nullptr);
#ifdef _WIN32
    check_bytes(original, "SAVEYZghijkl");
    CHECK(remove(original) == 0);
#else
    check_stream(before_replace, "SAVEYZghijkl");
#endif
    check_bytes(path, "abcdefghijkl");
}

static void check_partial_edits(const char *path)
{
    fail_resize = true;
    mapped_file_status shrink = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, shrink) {
        CHECK(mapped_file_erase(2, 2) == MAPPED_FILE_OK);
    } END_WRITE;
    fail_resize = false;
    CHECK(shrink == MAPPED_FILE_PARTIAL_WRITE);
    check_bytes(path, "abefghijklkl");

    fail_remap = true;
    mapped_file_status grow = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, grow) {
        CHECK(mapped_file_insert(2, "XY", 2) == MAPPED_FILE_OK);
    } END_WRITE;
    fail_remap = false;
    CHECK(grow == MAPPED_FILE_PARTIAL_WRITE);
    mapped_file_status recovered = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 0, recovered) {
        CHECK(size == 14 && memcmp(data, "abefghijklkl", 12) == 0);
    } ON_ERROR {}
    CHECK(recovered == MAPPED_FILE_OK);
}

#ifndef _WIN32
static int edit_fault_fd = -1;
static off_t edit_fault_size;
static bool fault_after_store_marker;

void mapped_file_test_edit_access(bool after_store_marker)
{
    if (edit_fault_fd < 0 || after_store_marker != fault_after_store_marker) return;
    int fd = edit_fault_fd;
    edit_fault_fd = -1;
    CHECK(ftruncate(fd, edit_fault_size) == 0);
}

static void check_atomic_faults(const char *path, int fd, size_t page, size_t width)
{
    for (volatile unsigned after = 0; after < 2; ++after) {
        CHECK(ftruncate(fd, (off_t)(3 * page)) == 0);
        // Observe the new length so the atomic scope starts with a fresh map.
        mapped_file_status stale = MAPPED_FILE_OK;
        MAPPED_FILE_READ(path, data, size, 0, stale) {} ON_ERROR {}
        CHECK(stale == MAPPED_FILE_CHANGED);
        fault_after_store_marker = after != 0;
        edit_fault_fd = fd;
        mapped_file_status patched = mapped_file_atomic_overwrite(path, 2 * page, "ABCDEFGH", width);
        CHECK(patched == (after ? MAPPED_FILE_WRITE_UNCONFIRMED : MAPPED_FILE_FAULT));
        CHECK(edit_fault_fd == -1);
        mapped_file_status recovered = MAPPED_FILE_OK;
        MAPPED_FILE_READ(path, data, size, 0, recovered) {
            CHECK(size == page && data[0] == 0);
        } ON_ERROR {}
        CHECK(recovered == MAPPED_FILE_OK);
    }
}

static void check_in_edit_faults(const char *path)
{
    size_t page = test_page_size();
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    edit_fault_size = (off_t)page;

    CHECK(ftruncate(fd, (off_t)(3 * page)) == 0);
    mapped_file_status erased = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, erased) {
        // Truncate after admission, just before the mapped tail is shifted.
        CHECK(edit_fault_fd == -1);
        edit_fault_fd = fd;
        CHECK(mapped_file_erase(0, 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(erased == MAPPED_FILE_PARTIAL_WRITE && edit_fault_fd == -1);
    mapped_file_status after_erase = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 0, after_erase) {
        CHECK(size == page && data[0] == 0);
    } ON_ERROR {}
    CHECK(after_erase == MAPPED_FILE_OK);

    check_atomic_faults(path, fd, page, 4);
    if (__atomic_always_lock_free(8, nullptr)) check_atomic_faults(path, fd, page, 8);

    mapped_file_status reused = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, reused) {
        CHECK(mapped_file_overwrite(0, "R", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(reused == MAPPED_FILE_OK);
    char byte;
    CHECK(pread(fd, &byte, 1, 0) == 1 && byte == 'R');
    CHECK(close(fd) == 0 && unlink(path) == 0);
    puts("PASS faults during erase and on both sides of the atomic store marker");
}
#endif

static bool fail_descriptor_sync;
static struct {
    struct { size_t offset, length; } views[8];
    unsigned view_count, sync_count, fail_view;
} observed_flush;

uint32_t mapped_file_test_view_flush(size_t offset, size_t length)
{
    unsigned index = observed_flush.view_count++;
    if (index < sizeof observed_flush.views / sizeof observed_flush.views[0]) {
        observed_flush.views[index].offset = offset;
        observed_flush.views[index].length = length;
    }
    return observed_flush.fail_view == index + 1 ? test_io_error : 0;
}

uint32_t mapped_file_test_descriptor_sync(void)
{
    ++observed_flush.sync_count;
    return fail_descriptor_sync ? test_io_error : 0;
}

static void expect_view(unsigned index, size_t offset, size_t length)
{
    CHECK(index < observed_flush.view_count);
    CHECK(observed_flush.views[index].offset == offset);
    CHECK(observed_flush.views[index].length == length);
}

static void reset_flush_trace(void)
{
    memset(&observed_flush, 0, sizeof observed_flush);
}

static void check_flush_ranges(const char *path)
{
    size_t page = test_page_size();
    size_t size = 10 * page + 13;
    FILE *f = open_test_file(path, "wbx");
    CHECK(fseek(f, (long)(size - 1), SEEK_SET) == 0);
    CHECK(fputc(0, f) == 0 && fclose(f) == 0);

    mapped_file_status empty = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, empty) {
        CHECK(mapped_file_overwrite(0, nullptr, 0) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(empty == MAPPED_FILE_OK && observed_flush.view_count == 0 && observed_flush.sync_count == 0);

    mapped_file_status single_page = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, single_page) {
        CHECK(mapped_file_overwrite(2 * page + 1, "A", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(single_page == MAPPED_FILE_OK && observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 2 * page, page);

    reset_flush_trace();
    mapped_file_status scattered = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, scattered) {
        CHECK(mapped_file_overwrite(4 * page + 1, "B", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(2 * page + 1, "C", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(3 * page - 1, "DE", 2) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(size - 1, "F", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(scattered == MAPPED_FILE_OK && observed_flush.view_count == 2 && observed_flush.sync_count == 1);
    expect_view(0, 2 * page, 3 * page);
    expect_view(1, 10 * page, 13);

    reset_flush_trace();
    mapped_file_status crossing = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, crossing) {
        CHECK(mapped_file_overwrite(page - 1, "GH", 2) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(crossing == MAPPED_FILE_OK && observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 0, 2 * page);

    reset_flush_trace();
    CHECK(mapped_file_atomic_overwrite(path, 6 * page + 2, "1234", 4) == MAPPED_FILE_OK);
    CHECK(observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 6 * page, page);

    reset_flush_trace();
    mapped_file_status resized = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, resized) {
        CHECK(mapped_file_insert(size, "J", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_erase(size - 1, 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(page, "K", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(resizes == 0);
    CHECK(resized == MAPPED_FILE_OK && observed_flush.view_count == 2 && observed_flush.sync_count == 1);
    expect_view(0, page, page);
    expect_view(1, 10 * page, 13);

    reset_flush_trace();
    mapped_file_status fragmented = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, fragmented) {
        for (size_t at = 0; at < 10 * page; at += 2 * page)
            CHECK(mapped_file_overwrite(at, "L", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(fragmented == MAPPED_FILE_OK && observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 0, size);

    reset_flush_trace();
    char backup[96];
    snprintf(backup, sizeof backup, "%s-backup", path);
    mapped_file_status backed = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, backed, backup) {
        CHECK(mapped_file_overwrite(page + 1, "M", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(backed == MAPPED_FILE_OK && observed_flush.view_count == 2 && observed_flush.sync_count == 2);
    expect_view(0, 0, size);
    expect_view(1, page, page);
    CHECK(remove(backup) == 0);

    reset_flush_trace();
    observed_flush.fail_view = 2;
    mapped_file_status view_error = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, view_error) {
        CHECK(mapped_file_overwrite(page, "N", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(3 * page, "O", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(view_error == MAPPED_FILE_PARTIAL_WRITE);
    CHECK(observed_flush.view_count == 2 && observed_flush.sync_count == 0);
    expect_view(0, page, page);
    expect_view(1, 3 * page, page);

    reset_flush_trace();
    fail_descriptor_sync = true;
    CHECK(mapped_file_atomic_overwrite(path, 2 * page, "P", 1) == MAPPED_FILE_WRITE_UNCONFIRMED);
#ifdef _WIN32
    CHECK(GetLastError() == test_io_error);
#else
    CHECK(errno == test_io_error);
#endif
    fail_descriptor_sync = false;
    CHECK(observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 2 * page, page);
    reset_flush_trace();
    fail_descriptor_sync = true;
    mapped_file_status status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, status) {
        CHECK(mapped_file_overwrite(0, "Q", 1) == MAPPED_FILE_OK);
    } END_WRITE;

    CHECK(status == MAPPED_FILE_PARTIAL_WRITE);
    CHECK(observed_flush.sync_count == 1);
    fail_descriptor_sync = false;
    MAPPED_FILE_WRITE(path, status) {
        mapped_file_insert(0, "abc", 3);
        mapped_file_erase(1, 2);
        mapped_file_insert(size, "XY", 2);
        CHECK(resizes == 0);
    } END_WRITE;
    CHECK(status == MAPPED_FILE_OK && resizes == 1);
    CHECK(remove(path) == 0);
}

static void check_atomic_boundaries(const char *path)
{
    size_t page = test_page_size();
    size_t length = 2 * page + 6;
    FILE *f = open_test_file(path, "wbx");
    CHECK(fseek(f, (long)(length - 1), SEEK_SET) == 0);
    CHECK(fputc('Z', f) == 'Z' && fclose(f) == 0);

    CHECK(mapped_file_atomic_overwrite(path, page - 4, "ABCD", 4) == MAPPED_FILE_OK);
    CHECK(mapped_file_atomic_overwrite(path, page, "EFGH", 4) == MAPPED_FILE_OK);
    CHECK(mapped_file_atomic_overwrite(path, 2 * page, "1234", 4) == MAPPED_FILE_OK);
    CHECK(observed_flush.view_count == 3 && observed_flush.sync_count == 3);
    expect_view(0, 0, page);
    expect_view(1, page, page);
    expect_view(2, 2 * page, 6);

    reset_flush_trace();
    CHECK(mapped_file_atomic_overwrite(path, page - 1, "xy", 2) == MAPPED_FILE_INVALID_ARGUMENT);
    // The two payload bytes fit, but their enclosing word runs past EOF.
    CHECK(mapped_file_atomic_overwrite(path, length - 2, "xy", 2) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(observed_flush.view_count == 0 && observed_flush.sync_count == 0);

    mapped_file_status result = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 0, result) {
        CHECK(size == length && data[page - 5] == 0 && data[page + 4] == 0);
        CHECK(memcmp(data + page - 4, "ABCDEFGH", 8) == 0);
        CHECK(memcmp(data + 2 * page, "1234\0Z", 6) == 0);
    } ON_ERROR {}
    CHECK(result == MAPPED_FILE_OK && remove(path) == 0);
    puts("PASS atomic writes at page boundaries and at EOF");
}

static bool stop_during_backup, fail_during_backup, fail_dir_sync;
#ifndef _WIN32
static thread_local unsigned dir_syncs;

uint32_t mapped_file_test_backup_dir_sync(void)
{
    ++dir_syncs;
    return fail_dir_sync ? test_io_error : 0;
}
#endif

static char reader_backup[96];
static atomic_bool reader_started, reader_entered;
#ifdef _WIN32
static HANDLE reader_thread;
static DWORD WINAPI read_backup(void *unused)
#else
static pthread_t reader_thread;
static void *read_backup(void *unused)
#endif
{
    (void)unused;
    atomic_store(&reader_started, true);
    mapped_file_status scope_status;
    MAPPED_FILE_READ(reader_backup, bytes, size, 0, scope_status) {
        atomic_store(&reader_entered, true);
        CHECK(size == 2 * 1024 * 1024 && bytes[size - 1] == 'Z');
    } ON_ERROR { abort(); }
    return 0;
}

static void pause_reader_test(void)
{
#ifdef _WIN32
    Sleep(10);
#else
    nanosleep(&(struct timespec){.tv_nsec = 10000000}, nullptr);
#endif
}

uint32_t mapped_file_test_backup_copy(void)
{
    if (reader_backup[0] && !atomic_load(&reader_started)) {
#ifdef _WIN32
        reader_thread = CreateThread(nullptr, 0, read_backup, nullptr, 0, nullptr);
        CHECK(reader_thread);
#else
        CHECK(pthread_create(&reader_thread, nullptr, read_backup, nullptr) == 0);
#endif
        while (!atomic_load(&reader_started)) pause_reader_test();
        pause_reader_test();
        CHECK(!atomic_load(&reader_entered));
    }
    if (stop_during_backup) _Exit(71);
    return fail_during_backup ? test_io_error : 0;
}

static void check_writer_released(const char *path)
{
    mapped_file_status status;
    MAPPED_FILE_WRITE(path, status) {} END_WRITE;
    CHECK(status == MAPPED_FILE_OK);
}

static int crash_case(const char *mode, const char *path, const char *backup)
{
    stop_during_backup = strcmp(mode, "copy") == 0;
    fail_during_backup = strcmp(mode, "copy_error") == 0;
    fail_dir_sync = strcmp(mode, "dirsync_error") == 0;
    mapped_file_status status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, status, backup) {
        CHECK(!fail_during_backup);
#ifndef _WIN32
        CHECK(dir_syncs == 1 && !fail_dir_sync);
#endif
        if (!strcmp(mode, "ready")) _Exit(72);
        CHECK(mapped_file_overwrite(0, "B", 1) == MAPPED_FILE_OK);
        if (!strcmp(mode, "editing")) _Exit(73);
        CHECK(mapped_file_erase(1, 1) == MAPPED_FILE_OK);
    } END_WRITE;
    if (fail_during_backup || fail_dir_sync) {
#ifdef _WIN32
        CHECK(status == MAPPED_FILE_IO_ERROR && GetLastError() == test_io_error);
#else
        CHECK(status == MAPPED_FILE_IO_ERROR && errno == test_io_error);
#endif
        check_writer_released(path);
        return 0;
    }
    CHECK(status == MAPPED_FILE_OK);
    return 0;
}

static int commit_case(const char *phase, const char *path)
{
    mapped_file_status status;
    MAPPED_FILE_WRITE(path, status, "saved.bin") {
        CHECK(mapped_file_insert(2, "X", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_insert(5, "Y", 1) == MAPPED_FILE_OK);
        commit_stop = phase;
    } END_WRITE;
    return 1;  // The parent must have killed us during END_WRITE.
}

static int reuse_file(const char *path)
{
    mapped_file_status status;
    MAPPED_FILE_WRITE(path, status) {
        CHECK(mapped_file_overwrite(0, "!", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(status == MAPPED_FILE_OK);
    return 0;
}

#if defined(__linux__) || defined(_WIN32)
static int full_disk_case(const char *path, bool grow)
{
    static const char insert[256 * 1024] = {};
    bool entered = false;
    mapped_file_status status;
    MAPPED_FILE_WRITE(path, status, "saved.bin") {
        entered = true;
        CHECK(grow && mapped_file_insert(0, insert, sizeof insert) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(entered == grow);
#ifdef _WIN32
    // NTFS can reject the resize itself before any mapped byte changes.
    if (status == MAPPED_FILE_IO_ERROR) {
        DWORD error = GetLastError();
        CHECK(error == ERROR_DISK_FULL || error == ERROR_HANDLE_DISK_FULL);
        check_writer_released(path);
        puts("unchanged");
        return 0;
    }
#endif
    CHECK(status == (grow ? MAPPED_FILE_PARTIAL_WRITE : MAPPED_FILE_IO_ERROR));
    check_writer_released(path);
    puts(grow ? "partial" : "unchanged");
    return 0;
}
#endif

static void check_backup(const char *path)
{
    char backup[96];
    snprintf(backup, sizeof backup, "%s-snapshot", path);
    mapped_file_status saved = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, saved, backup) {
        check_bytes(backup, "abcdefghijkl");
        CHECK(mapped_file_overwrite(0, "B", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_erase(20, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    } END_WRITE;
    CHECK(saved == MAPPED_FILE_INVALID_ARGUMENT);
    check_bytes(backup, "abcdefghijkl");
    check_bytes(path, "abcdefghijkl");
    mapped_file_status exists = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, exists, backup) { abort(); } END_WRITE;
    CHECK(exists == MAPPED_FILE_IO_ERROR);
    check_bytes(backup, "abcdefghijkl");
    mapped_file_status alias = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, alias, path) { abort(); } END_WRITE;
    CHECK(alias == MAPPED_FILE_IO_ERROR);
    CHECK(remove(backup) == 0);
#ifndef _WIN32
    fail_descriptor_sync = true;
#endif
    mapped_file_status empty = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, empty) {
        CHECK(mapped_file_erase(0, 12) == MAPPED_FILE_OK);
    } END_WRITE;
#ifndef _WIN32
    CHECK(empty == MAPPED_FILE_PARTIAL_WRITE && errno == EIO);
    fail_descriptor_sync = false;
#else
    CHECK(empty == MAPPED_FILE_OK);
#endif
    mapped_file_status from_empty = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, from_empty, backup) {
        CHECK(mapped_file_insert(0, "abcdefghijkl", 12) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(from_empty == MAPPED_FILE_OK);
    FILE *f = open_test_file(backup, "rb");
    CHECK(fgetc(f) == EOF && !ferror(f) && fclose(f) == 0 && remove(backup) == 0);
}

#if !defined(_WIN32) && !defined(__ANDROID__)
static bool cancel_on_upgrade;
static thread_local bool cancel_on_dispose;

void mapped_file_test_before_upgrade(void)
{
    if (!cancel_on_upgrade) return;
    cancel_on_upgrade = false;
    CHECK(pthread_cancel(pthread_self()) == 0);
    pthread_testcancel();
}

void mapped_file_test_before_dispose(void)
{
    if (cancel_on_dispose) {
        cancel_on_dispose = false;
        CHECK(pthread_cancel(pthread_self()) == 0);
        pthread_testcancel();
    }
}

static void check_one_byte(const char *path)
{
    mapped_file_status status;
    MAPPED_FILE_READ(path, bytes, size, 0, status) {
        CHECK(size == 1 && bytes[0] == 'A');
    } ON_ERROR {
        abort();
    }
    CHECK(status == MAPPED_FILE_OK);
}

static void *cancel_eviction_reader(void *path)
{
    cancel_on_dispose = true;
    check_one_byte(path);
    return nullptr;
}

static void check_eviction_cancellation(const char *prefix)
{
    char paths[33][96];
    for (unsigned i = 0; i < 33; ++i) {
        snprintf(paths[i], sizeof paths[i], "%s-%u", prefix, i);
        FILE *file = open_test_file(paths[i], "wbx");
        CHECK(fputc('A', file) == 'A' && fclose(file) == 0);
        if (i < 32) {
            check_one_byte(paths[i]);
        }
    }

    pthread_t reader;
    void *result;
    CHECK(pthread_create(&reader, nullptr, cancel_eviction_reader, paths[32]) == 0);
    CHECK(pthread_join(reader, &result) == 0 && result == PTHREAD_CANCELED);

    check_one_byte(paths[0]);
    check_one_byte(paths[32]);
    mapped_file_status status;
    MAPPED_FILE_WRITE(paths[32], status) {
        CHECK(mapped_file_overwrite(0, "B", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(status == MAPPED_FILE_OK);
    for (unsigned i = 0; i < 33; ++i) {
        CHECK(remove(paths[i]) == 0);
    }
}

static int check_cached_permissions(const char *path)
{
    if (geteuid() == 0) {
        return 77;
    }
    FILE *file = open_test_file(path, "wbx");
    CHECK(fputc('A', file) == 'A' && fclose(file) == 0);

    mapped_file_status status;
    MAPPED_FILE_WRITE(path, status) {
        CHECK(mapped_file_overwrite(0, "A", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(status == MAPPED_FILE_OK);

    CHECK(chmod(path, S_IRUSR) == 0);
    check_one_byte(path);
    MAPPED_FILE_WRITE(path, status) { abort(); } END_WRITE;
    CHECK(status == MAPPED_FILE_IO_ERROR && errno == EACCES);

    CHECK(chmod(path, 0) == 0);
    MAPPED_FILE_READ(path, data, size, 0, status) { abort(); } ON_ERROR {}
    CHECK(status == MAPPED_FILE_IO_ERROR && errno == EACCES);
    CHECK(chmod(path, S_IRUSR | S_IWUSR) == 0);
    check_one_byte(path);
    CHECK(remove(path) == 0);
    return 0;
}

static void *upgrade_writer(void *path)
{
    mapped_file_status status;
    MAPPED_FILE_WRITE(path, status) { abort(); } END_WRITE;
    if (status != MAPPED_FILE_OK) { abort(); }
    return nullptr;
}

static void check_upgrade_cancellation(char *path)
{
    FILE *file = open_test_file(path, "wbx");
    CHECK(fputc('A', file) == 'A' && fclose(file) == 0);
    mapped_file_status status;
    MAPPED_FILE_READ(path, bytes, size, 0, status) {
        CHECK(size == 1 && bytes[0] == 'A');
    } ON_ERROR { abort(); }

    cancel_on_upgrade = true;
    pthread_t writer;
    void *result;
    CHECK(pthread_create(&writer, nullptr, upgrade_writer, path) == 0);
    CHECK(pthread_join(writer, &result) == 0 && result == PTHREAD_CANCELED);
    CHECK(!cancel_on_upgrade);

    MAPPED_FILE_READ(path, bytes, size, 0, status) {
        CHECK(size == 1 && bytes[0] == 'A');
    } ON_ERROR { abort(); }
    MAPPED_FILE_WRITE(path, status) {
        CHECK(mapped_file_overwrite(0, "B", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    if (status != MAPPED_FILE_OK) { abort(); }
    file = open_test_file(path, "rb");
    CHECK(fgetc(file) == 'B' && fgetc(file) == EOF && !ferror(file) && fclose(file) == 0);
    CHECK(remove(path) == 0);
}
#endif

int main(int argc, char **argv)
{
#ifdef __ANDROID__
    struct sigaction action = {.sa_handler = SIG_DFL};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGBUS, &action, nullptr) == 0);
#endif
#ifdef _WIN32
    unsigned long pid = GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    if (argc == 4 && !strcmp(argv[1], "--stop-commit")) return commit_case(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "--reuse")) return reuse_file(argv[2]);
#if defined(__linux__) || defined(_WIN32)
    if (argc == 3 && !strcmp(argv[1], "--full-backup")) return full_disk_case(argv[2], false);
    if (argc == 3 && !strcmp(argv[1], "--full-grow")) return full_disk_case(argv[2], true);
#endif
    if (argc >= 3) return crash_case(argv[1], argv[2], argc == 4 ? argv[3] : "saved.bin");
    char path[64];
    snprintf(path, sizeof path, "atomic-confirmation-%lu", pid);
#if !defined(_WIN32) && !defined(__ANDROID__)
    if (argc == 2 && !strcmp(argv[1], "--cancel-upgrade")) {
        check_upgrade_cancellation(path);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--cancel-eviction")) {
        check_eviction_cancellation(path);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--cached-permissions")) {
        return check_cached_permissions(path);
    }
#endif
    if (argc == 2 && !strcmp(argv[1], "--batch-work")) {
        check_batch_work(path);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--backup-reader")) {
        snprintf(reader_backup, sizeof reader_backup, "%s-copy", path);
        FILE *source = open_test_file(path, "wbx");
        CHECK(fseek(source, 2 * 1024 * 1024 - 1, SEEK_SET) == 0);
        CHECK(fputc('Z', source) == 'Z' && fclose(source) == 0);
        mapped_file_status scope_status;
        MAPPED_FILE_WRITE(path, scope_status, reader_backup) {
#ifdef _WIN32
            CHECK(WaitForSingleObject(reader_thread, 5000) == WAIT_OBJECT_0);
            CloseHandle(reader_thread);
#else
            CHECK(pthread_join(reader_thread, nullptr) == 0);
#endif
            CHECK(atomic_load(&reader_entered));
        } END_WRITE;
        CHECK(scope_status == MAPPED_FILE_OK);
        CHECK(remove(path) == 0 && remove(reader_backup) == 0);
        return 0;
    }
#ifndef _WIN32
    if (argc == 2 && !strcmp(argv[1], "--guard-backup")) {
        char backup[96];
        snprintf(backup, sizeof backup, "%s-copy", path);
        CHECK(signal(SIGBUS, SIG_IGN) != SIG_ERR);
        CHECK(fclose(open_test_file(path, "wbx")) == 0);
        mapped_file_status scope_status;
        MAPPED_FILE_WRITE(path, scope_status, backup) { abort(); } END_WRITE;
        CHECK(scope_status == MAPPED_FILE_UNAVAILABLE);
        CHECK(access(backup, F_OK) == -1 && errno == ENOENT && remove(path) == 0);
        return 0;
    }
#endif
    if (argc == 2 && strcmp(argv[1], "--flush-ranges") == 0) {
        check_flush_ranges(path);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--atomic-boundaries") == 0) {
        check_atomic_boundaries(path);
        return 0;
    }
#ifndef _WIN32
    if (argc == 2 && strcmp(argv[1], "--in-edit-faults") == 0) {
        check_in_edit_faults(path);
        return 0;
    }
#endif
    FILE *f = open_test_file(path, "wbx");
    CHECK(fwrite("abcdefghijkl", 1, 12, f) == 12 && fclose(f) == 0);

    check_exit_native_error(path);
    check_backup(path);
    flushes = 0;
    fail_flush = true;
    CHECK(mapped_file_atomic_overwrite(path, 6, "FAIL", 4) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(flushes == 0);
    check_bytes(path, "abcdefghijkl");

    // Exercise the native 4-byte and 8-byte store paths, respectively.
    CHECK(mapped_file_atomic_overwrite(path, 0, "1234", 4) == MAPPED_FILE_WRITE_UNCONFIRMED);
#ifdef _WIN32
    CHECK(GetLastError() == ERROR_WRITE_FAULT);
#else
    CHECK(errno == EIO);
#endif
    check_bytes(path, "1234efghijkl");
    CHECK(mapped_file_atomic_overwrite(path, 2, "WXYZ", 4) == MAPPED_FILE_WRITE_UNCONFIRMED);
    check_bytes(path, "12WXYZghijkl");
    CHECK(flushes == 2);

    // Early scope completion still reports a failed flush.
    CHECK(finish_inside_write(path) == MAPPED_FILE_PARTIAL_WRITE && flushes == 3);
    check_bytes(path, "E2WXYZghijkl");
    mapped_file_status ordinary = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, ordinary) {
        CHECK(mapped_file_overwrite(0, "a", 1) == MAPPED_FILE_OK);
    } END_WRITE;
    CHECK(ordinary == MAPPED_FILE_PARTIAL_WRITE && flushes == 4);

    fail_flush = false;
    CHECK(mapped_file_atomic_overwrite(path, 0, "done", 4) == MAPPED_FILE_OK);
    check_bytes(path, "doneYZghijkl");
    check_replaced_after_flush(path);
    check_partial_edits(path);
    CHECK(remove(path) == 0);
}
