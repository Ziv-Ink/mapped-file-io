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
#include <time.h>
#include <unistd.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static unsigned flushes;
static bool fail_flush, fail_resize, fail_remap;
static bool overwrite_last_error;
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
    ++flushes;
    return fail_flush ? test_io_error : 0;
}

void mapped_file_test_after_flush(void)
{
    if (overwrite_last_error) set_test_error(456);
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
    return fail_remap ? test_io_error : 0;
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

static void check_in_edit_faults(const char *path)
{
    size_t page = test_page_size();
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    edit_fault_size = (off_t)page;

    CHECK(ftruncate(fd, (off_t)(3 * page)) == 0);
    mapped_file_status erased = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 1, erased) {
        // Truncate after admission, just before the mapped tail is shifted.
        CHECK(edit_fault_fd == -1);
        edit_fault_fd = fd;
        mapped_file_erase(0, 1);
        abort();
    } ON_ERROR {}
    CHECK(erased == MAPPED_FILE_PARTIAL_WRITE && edit_fault_fd == -1);
    mapped_file_status after_erase = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 0, after_erase) {
        CHECK(size == page && data[0] == 0);
    } ON_ERROR {}
    CHECK(after_erase == MAPPED_FILE_OK);

    for (unsigned after = 0; after < 2; ++after) {
        CHECK(ftruncate(fd, (off_t)(3 * page)) == 0);
        // Observe the new length so the atomic scope starts with a fresh map.
        mapped_file_status stale = MAPPED_FILE_OK;
        MAPPED_FILE_READ(path, data, size, 0, stale) {} ON_ERROR {}
        CHECK(stale == MAPPED_FILE_CHANGED);
        fault_after_store_marker = after != 0;
        edit_fault_fd = fd;
        mapped_file_status patched = mapped_file_atomic_overwrite(path, 2 * page, "ABCD", 4);
        CHECK(patched == (after ? MAPPED_FILE_WRITE_UNCONFIRMED : MAPPED_FILE_FAULT));
        CHECK(edit_fault_fd == -1);
        mapped_file_status recovered = MAPPED_FILE_OK;
        MAPPED_FILE_READ(path, data, size, 0, recovered) {
            CHECK(size == page && data[0] == 0);
        } ON_ERROR {}
        CHECK(recovered == MAPPED_FILE_OK);
    }

    mapped_file_status reused = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, reused) {
        CHECK(mapped_file_overwrite(0, "R", 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(reused == MAPPED_FILE_OK);
    char byte;
    CHECK(pread(fd, &byte, 1, 0) == 1 && byte == 'R');
    CHECK(close(fd) == 0 && unlink(path) == 0);
    puts("PASS faults during erase and on both sides of the atomic store marker");
}
#endif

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

static void check_exit_native_error(const char *path)
{
    overwrite_last_error = true;
    for (unsigned mode = 0; mode < 3; ++mode) {
        mapped_file_status status;
        unsigned hooks = 0;
        fail_flush = mode == 2;
        uint32_t expected = fail_flush ? test_io_error : 123;
        MAPPED_FILE_WRITE(path, data, size, 1, status) {
            CHECK(mapped_file_overwrite(0, "a", 1) == MAPPED_FILE_OK);
            if (mode == 0) EXIT(caller_io_error());
            RETRY(caller_io_error());
        } ON_ERROR {
            CHECK(get_test_error() == expected);
            CHECK(status == MAPPED_FILE_PARTIAL_WRITE);
            ++hooks;
            set_test_error(789);
        }
        CHECK(get_test_error() == expected);
        CHECK(hooks == 1 && status == MAPPED_FILE_PARTIAL_WRITE);
    }
    fail_flush = false;
    overwrite_last_error = false;
}

static void check_bytes(const char *path, const char *expected)
{
    check_stream(open_test_file(path, "rb"), expected);
}

static mapped_file_status finish_inside_write(const char *path)
{
    mapped_file_status status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, status) {
        CHECK(mapped_file_overwrite(0, "E", 1) == MAPPED_FILE_OK);
        break;
    } ON_ERROR {}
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
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, shrink) {
        CHECK(mapped_file_erase(2, 2) == MAPPED_FILE_IO_ERROR);
        CHECK(file_bytes == nullptr && file_size == 0);
    } ON_ERROR {}
    fail_resize = false;
    CHECK(shrink == MAPPED_FILE_PARTIAL_WRITE);
    check_bytes(path, "abefghijklkl");

    fail_remap = true;
    mapped_file_status grow = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, grow) {
        CHECK(mapped_file_insert(2, "XY", 2) == MAPPED_FILE_IO_ERROR);
        CHECK(file_bytes == nullptr && file_size == 0);
    } ON_ERROR {}
    fail_remap = false;
    CHECK(grow == MAPPED_FILE_PARTIAL_WRITE);
    mapped_file_status recovered = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 0, recovered) {
        CHECK(size == 14 && memcmp(data, "abefghijklkl", 12) == 0);
    } ON_ERROR {}
    CHECK(recovered == MAPPED_FILE_OK);
}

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
static bool stop_during_backup, fail_during_backup;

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

static int crash_case(const char *mode, const char *path, const char *backup)
{
    stop_during_backup = strcmp(mode, "copy") == 0;
    fail_during_backup = strcmp(mode, "copy_error") == 0;
    mapped_file_status status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, status, backup) {
        CHECK(!fail_during_backup);
        if (!strcmp(mode, "ready")) _Exit(72);
        CHECK(mapped_file_overwrite(0, "B", 1) == MAPPED_FILE_OK);
        if (!strcmp(mode, "editing")) _Exit(73);
        CHECK(mapped_file_erase(1, 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    if (fail_during_backup) {
#ifdef _WIN32
        CHECK(status == MAPPED_FILE_IO_ERROR && GetLastError() == test_io_error);
#else
        CHECK(status == MAPPED_FILE_IO_ERROR && errno == test_io_error);
#endif
        return 0;
    }
    CHECK(status == MAPPED_FILE_OK);
    return 0;
}

static void check_backup(const char *path)
{
    char backup[96];
    snprintf(backup, sizeof backup, "%s-snapshot", path);
    mapped_file_status saved = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, saved, backup) {
        check_bytes(backup, "abcdefghijkl");
        CHECK(mapped_file_overwrite(0, "B", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_erase(20, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    } ON_ERROR {}
    if (saved != MAPPED_FILE_PARTIAL_WRITE) fprintf(stderr, "backup scope status %d, errno %d\n", saved, errno);
    CHECK(saved == MAPPED_FILE_PARTIAL_WRITE);
    check_bytes(backup, "abcdefghijkl");
    check_bytes(path, "Bbcdefghijkl");
    mapped_file_status exists = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 2, exists, backup) { abort(); } ON_ERROR {}
    CHECK(exists == MAPPED_FILE_IO_ERROR);
    check_bytes(backup, "abcdefghijkl");
    mapped_file_status alias = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, alias, path) { abort(); } ON_ERROR {}
    CHECK(alias == MAPPED_FILE_IO_ERROR);
    CHECK(remove(backup) == 0);
#ifndef _WIN32
    fail_descriptor_sync = true;
#endif
    mapped_file_status empty = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, empty) {
        CHECK(mapped_file_erase(0, 12) == MAPPED_FILE_OK);
    } ON_ERROR {}
#ifndef _WIN32
    CHECK(empty == MAPPED_FILE_PARTIAL_WRITE && errno == EIO);
    fail_descriptor_sync = false;
#else
    CHECK(empty == MAPPED_FILE_OK);
#endif
    mapped_file_status from_empty = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, from_empty, backup) {
        CHECK(mapped_file_insert(0, "abcdefghijkl", 12) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(from_empty == MAPPED_FILE_OK);
    FILE *f = open_test_file(backup, "rb");
    CHECK(fgetc(f) == EOF && !ferror(f) && fclose(f) == 0 && remove(backup) == 0);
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
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, empty) {
        CHECK(mapped_file_overwrite(0, nullptr, 0) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(empty == MAPPED_FILE_OK && observed_flush.view_count == 0 && observed_flush.sync_count == 0);

    mapped_file_status single_page = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, single_page) {
        CHECK(mapped_file_overwrite(2 * page + 1, "A", 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(single_page == MAPPED_FILE_OK && observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 2 * page, page);

    reset_flush_trace();
    mapped_file_status scattered = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, scattered) {
        CHECK(mapped_file_overwrite(4 * page + 1, "B", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(2 * page + 1, "C", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(3 * page - 1, "DE", 2) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(size - 1, "F", 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(scattered == MAPPED_FILE_OK && observed_flush.view_count == 2 && observed_flush.sync_count == 1);
    expect_view(0, 2 * page, 3 * page);
    expect_view(1, 10 * page, 13);

    reset_flush_trace();
    mapped_file_status crossing = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, crossing) {
        CHECK(mapped_file_overwrite(page - 1, "GH", 2) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(crossing == MAPPED_FILE_OK && observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 0, 2 * page);

    reset_flush_trace();
    CHECK(mapped_file_atomic_overwrite(path, 6 * page + 2, "1234", 4) == MAPPED_FILE_OK);
    CHECK(observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 6 * page, page);

    reset_flush_trace();
    mapped_file_status resized = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, resized) {
        CHECK(mapped_file_insert(size, "J", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_erase(size, 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(page, "K", 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(resized == MAPPED_FILE_OK && observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 0, size);

    reset_flush_trace();
    mapped_file_status fragmented = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, fragmented) {
        for (size_t at = 0; at < 10 * page; at += 2 * page)
            CHECK(mapped_file_overwrite(at, "L", 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(fragmented == MAPPED_FILE_OK && observed_flush.view_count == 1 && observed_flush.sync_count == 1);
    expect_view(0, 0, size);

    reset_flush_trace();
    char backup[96];
    snprintf(backup, sizeof backup, "%s-backup", path);
    mapped_file_status backed = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, backed, backup) {
        CHECK(mapped_file_overwrite(page + 1, "M", 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(backed == MAPPED_FILE_OK && observed_flush.view_count == 2 && observed_flush.sync_count == 2);
    expect_view(0, 0, size);
    expect_view(1, page, page);
    CHECK(remove(backup) == 0);

    reset_flush_trace();
    observed_flush.fail_view = 2;
    unsigned flush_failures = 0;
    mapped_file_status view_error = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, view_error) {
        CHECK(mapped_file_overwrite(page, "N", 1) == MAPPED_FILE_OK);
        CHECK(mapped_file_overwrite(3 * page, "O", 1) == MAPPED_FILE_OK);
    } ON_ERROR {
        CHECK(view_error == MAPPED_FILE_PARTIAL_WRITE);
        ++flush_failures;
    }
    CHECK(flush_failures == 1 && view_error == MAPPED_FILE_PARTIAL_WRITE);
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
    MAPPED_FILE_WRITE(path, bytes, size, 0, status) {
        CHECK(mapped_file_overwrite(0, "Q", 1) == MAPPED_FILE_OK);
        RETRY(MAPPED_FILE_CHANGED);
    } ON_ERROR { CHECK(status == MAPPED_FILE_PARTIAL_WRITE); }

    CHECK(status == MAPPED_FILE_PARTIAL_WRITE);
    CHECK(observed_flush.sync_count == 1);
    fail_descriptor_sync = false;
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

#if !defined(_WIN32) && !defined(__ANDROID__)
static bool cancel_on_upgrade;

void mapped_file_test_before_upgrade(void)
{
    if (!cancel_on_upgrade) return;
    cancel_on_upgrade = false;
    CHECK(pthread_cancel(pthread_self()) == 0);
    pthread_testcancel();
}

static void *upgrade_writer(void *path)
{
    mapped_file_status status;
    MAPPED_FILE_WRITE(path, bytes, size, 0, status) { abort(); } ON_ERROR { abort(); }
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
    MAPPED_FILE_WRITE(path, bytes, size, 0, status) {
        CHECK(mapped_file_overwrite(0, "B", 1) == MAPPED_FILE_OK);
    } ON_ERROR { abort(); }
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
    if (argc >= 3) return crash_case(argv[1], argv[2], argc == 4 ? argv[3] : "saved.bin");
    char path[64];
    snprintf(path, sizeof path, "atomic-confirmation-%lu", pid);
#if !defined(_WIN32) && !defined(__ANDROID__)
    if (argc == 2 && !strcmp(argv[1], "--cancel-upgrade")) {
        check_upgrade_cancellation(path);
        return 0;
    }
#endif
    if (argc == 2 && !strcmp(argv[1], "--backup-reader")) {
        snprintf(reader_backup, sizeof reader_backup, "%s-copy", path);
        FILE *source = open_test_file(path, "wbx");
        CHECK(fseek(source, 2 * 1024 * 1024 - 1, SEEK_SET) == 0);
        CHECK(fputc('Z', source) == 'Z' && fclose(source) == 0);
        mapped_file_status scope_status;
        MAPPED_FILE_WRITE(path, bytes, size, 0, scope_status, reader_backup) {
#ifdef _WIN32
            CHECK(WaitForSingleObject(reader_thread, 5000) == WAIT_OBJECT_0);
            CloseHandle(reader_thread);
#else
            CHECK(pthread_join(reader_thread, nullptr) == 0);
#endif
            CHECK(atomic_load(&reader_entered));
        } ON_ERROR { abort(); }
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
        MAPPED_FILE_WRITE(path, bytes, size, 0, scope_status, backup) { abort(); } ON_ERROR {
            CHECK(scope_status == MAPPED_FILE_UNAVAILABLE);
        }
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
    MAPPED_FILE_WRITE(path, file_bytes, file_size, 0, ordinary) {
        CHECK(mapped_file_overwrite(0, "a", 1) == MAPPED_FILE_OK);
    } ON_ERROR {}
    CHECK(ordinary == MAPPED_FILE_PARTIAL_WRITE && flushes == 4);

    fail_flush = false;
    CHECK(mapped_file_atomic_overwrite(path, 0, "done", 4) == MAPPED_FILE_OK);
    check_bytes(path, "doneYZghijkl");
    check_replaced_after_flush(path);
    check_partial_edits(path);
    CHECK(remove(path) == 0);
}
