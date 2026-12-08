#define _POSIX_C_SOURCE 200809L

#include "mapped_file_io.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

typedef enum { NORMAL_FLUSH, FAIL_FLUSH, REPLACE_PATH, INTERRUPT_FLUSH } flush_test;

static flush_test scenario;
static unsigned flush_calls;
static char edited_path[80];
static char moved_path[80];
static char replacement_path[80];

int __real_fsync(int file);

int __wrap_fsync(int file)
{
    ++flush_calls;
    if (scenario == FAIL_FLUSH) {
        errno = EIO;
        return -1;
    }
    if (scenario == INTERRUPT_FLUSH && flush_calls == 1) {
        errno = EINTR;
        return -1;
    }

    const int result = __real_fsync(file);
    if (result == 0 && scenario == REPLACE_PATH) {
        CHECK(rename(edited_path, moved_path) == 0);
        CHECK(rename(replacement_path, edited_path) == 0);
    }
    return result;
}

static void create_file(const char *path, const char *contents)
{
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL);
    CHECK(fputs(contents, file) >= 0);
    CHECK(fclose(file) == 0);
}

static void check_contents(const char *path, const char *expected)
{
    FILE *file = fopen(path, "rb");
    CHECK(file != NULL);
    char contents[32];
    const size_t size = fread(contents, 1, sizeof(contents), file);
    CHECK(size == strlen(expected) && memcmp(contents, expected, size) == 0);
    CHECK(fclose(file) == 0);
}

static void check_scoped_flush(void)
{
    char path[80], original_path[80];
    CHECK(snprintf(path, sizeof(path), "mapped-scope-%u.bin", (unsigned)getpid()) > 0);
    memcpy(original_path, path, strlen(path) + 1);
    create_file(path, "abc");

    scenario = NORMAL_FLUSH;
    flush_calls = 0;
    mapped_status status;
    MAPPED_WRITE_SCOPE(path, status) {
        path[0] = '\0'; /* The session owns a copy of the path. */
        CHECK(mapped_write(1, (const uint8_t *)"XY", 2) == MAPPED_OK);
        CHECK(mapped_insert(3, (const uint8_t *)"Z", 1) == MAPPED_OK);
        CHECK(mapped_erase(0, 1) == MAPPED_OK);
        CHECK(flush_calls == 0);
    }
    CHECK(status == MAPPED_OK);
    CHECK(flush_calls == 1);
    check_contents(original_path, "XYZ");

    CHECK(mapped_write_begin(original_path) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    CHECK(flush_calls == 1);

    scenario = FAIL_FLUSH;
    MAPPED_WRITE_SCOPE(original_path, status) {
        CHECK(mapped_write(0, (const uint8_t *)"A", 1) == MAPPED_OK);
    }
    CHECK(status == MAPPED_ERR_FLUSH_FAILED);
    CHECK(flush_calls == 2);
    check_contents(original_path, "AYZ");

    CHECK(mapped_write_begin(original_path) == MAPPED_OK);
    CHECK(mapped_write(1, (const uint8_t *)"B", 1) == MAPPED_OK);
    CHECK(mapped_erase(3, 1) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_end() == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(flush_calls == 3);
    check_contents(original_path, "ABZ");

    scenario = NORMAL_FLUSH;
    create_file(original_path, "ABCD");
    CHECK(mapped_atomic_write(original_path, 1, (const uint8_t *)"X", 1) == MAPPED_OK);
    CHECK(flush_calls == 4);
    CHECK(mapped_write_end() == MAPPED_ERR_NO_WRITE_SESSION);
    check_contents(original_path, "AXCD");
    CHECK(remove(original_path) == 0);
}

int main(void)
{
    const unsigned pid = (unsigned)getpid();
    CHECK(snprintf(edited_path, sizeof(edited_path), "mapped-write-%u.bin", pid) > 0);
    CHECK(snprintf(moved_path, sizeof(moved_path), "mapped-moved-%u.bin", pid) > 0);
    CHECK(snprintf(replacement_path, sizeof(replacement_path), "mapped-replacement-%u.bin", pid) > 0);
    create_file(edited_path, "abc");
    scenario = FAIL_FLUSH;
    CHECK(mapped_write_begin(edited_path) == MAPPED_OK);
    CHECK(mapped_write(1, (const uint8_t *)"X", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_ERR_FLUSH_FAILED);
    CHECK(flush_calls == 1);
    check_contents(edited_path, "aXc");

    create_file(replacement_path, "replacement");
    scenario = REPLACE_PATH;
    flush_calls = 0;
    CHECK(mapped_write_begin(edited_path) == MAPPED_OK);
    CHECK(mapped_write(1, (const uint8_t *)"Y", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_ERR_WRITE_UNCONFIRMED);
    CHECK(flush_calls == 1);
    check_contents(edited_path, "replacement");
    check_contents(moved_path, "aYc");

    scenario = INTERRUPT_FLUSH;
    flush_calls = 0;
    CHECK(mapped_write_begin(edited_path) == MAPPED_OK);
    CHECK(mapped_insert(0, (const uint8_t *)"Z", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    CHECK(flush_calls == 2);
    check_contents(edited_path, "Zreplacement");

    CHECK(remove(edited_path) == 0 && remove(moved_path) == 0);
    check_scoped_flush();
    return 0;
}
