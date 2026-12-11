#include "../mapped_file_io.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <share.h>
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static unsigned flushes;
static bool fail_flush, fail_resize, fail_remap;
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

uint32_t mapped_file_test_flush_error(void)
{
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
    return fail_remap ? test_io_error : 0;
}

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

static mapped_file_status return_inside_write(const char *path)
{
    MAPPED_FILE_WRITE(path, status) {
        CHECK(mapped_file_overwrite(0, "E", 1) == MAPPED_FILE_OK);
        return status;
    } MAPPED_FILE_END();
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
    MAPPED_FILE_WRITE(path, shrink) {
        CHECK(mapped_file_erase(2, 2) == MAPPED_FILE_IO_ERROR);
    } MAPPED_FILE_END();
    fail_resize = false;
    CHECK(shrink == MAPPED_FILE_IO_ERROR);
    check_bytes(path, "abefghijklkl");

    fail_remap = true;
    MAPPED_FILE_WRITE(path, grow) {
        CHECK(mapped_file_insert(2, "XY", 2) == MAPPED_FILE_IO_ERROR);
    } MAPPED_FILE_END();
    fail_remap = false;
    CHECK(grow == MAPPED_FILE_IO_ERROR);
    MAPPED_FILE_READ(path, recovered) {
        CHECK(size == 14 && memcmp(data, "abefghijklkl", 12) == 0);
    } MAPPED_FILE_END();
    CHECK(recovered == MAPPED_FILE_OK);
}

int main(void)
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
    char path[64];
    snprintf(path, sizeof path, "atomic-confirmation-%lu", pid);
    FILE *f = open_test_file(path, "wbx");
    CHECK(fwrite("abcdefghijkl", 1, 12, f) == 12 && fclose(f) == 0);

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

    // The return expression is evaluated before cleanup attempts the flush.
    CHECK(return_inside_write(path) == MAPPED_FILE_OK && flushes == 3);
    check_bytes(path, "E2WXYZghijkl");
    MAPPED_FILE_WRITE(path, ordinary) {
        CHECK(mapped_file_overwrite(0, "a", 1) == MAPPED_FILE_OK);
    } MAPPED_FILE_END();
    CHECK(ordinary == MAPPED_FILE_IO_ERROR && flushes == 4);

    fail_flush = false;
    CHECK(mapped_file_atomic_overwrite(path, 0, "done", 4) == MAPPED_FILE_OK);
    check_bytes(path, "doneYZghijkl");
    check_replaced_after_flush(path);
    check_partial_edits(path);
    CHECK(remove(path) == 0);
}
