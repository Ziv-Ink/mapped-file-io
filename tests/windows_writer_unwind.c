#include "mapped_file_io.h"
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void probe_lock(const char *path, bool held)
{
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(file != INVALID_HANDLE_VALUE);
    OVERLAPPED range = {};
    BOOL locked = LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                             0, 1, 0, &range);
    if (held) CHECK(!locked && GetLastError() == ERROR_LOCK_VIOLATION);
    else CHECK(locked && UnlockFileEx(file, 0, 1, 0, &range));
    CHECK(CloseHandle(file));
}

enum { test_exception = 0x2000af01 };

static void interrupt_write(const char *exe, const char *path, mapped_file_status *result)
{
    MAPPED_FILE_WRITE(path, *result) {
        CHECK(mapped_file_overwrite(0, "X", 1) == MAPPED_FILE_OK);
        CHECK(_spawnl(_P_WAIT, exe, exe, path, "held", nullptr) == 0);
        RaiseException(test_exception, 0, 0, nullptr);
    } END_WRITE;
}

int main(int argc, char **argv)
{
    if (argc == 3) {
        probe_lock(argv[1], strcmp(argv[2], "held") == 0);
        return 0;
    }
    char path[80];
    snprintf(path, sizeof path, "writer-unwind-%lu", GetCurrentProcessId());
    FILE *seed = fopen(path, "wbx");
    CHECK(seed && fputc('A', seed) == 'A' && fclose(seed) == 0);
    mapped_file_status status = MAPPED_FILE_OK;
    __try {
        interrupt_write(argv[0], path, &status);
        CHECK(false);
    } __except (GetExceptionCode() == test_exception ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        CHECK(_spawnl(_P_WAIT, argv[0], argv[0], path, "released", nullptr) == 0);
    }
    CHECK(status == MAPPED_FILE_UNAVAILABLE);
    MAPPED_FILE_READ(path, data, size, 0, status) {
        CHECK(size == 1 && data[0] == 'A');
    } ON_ERROR {}
    CHECK(status == MAPPED_FILE_OK);
    MAPPED_FILE_WRITE(path, status) { CHECK(mapped_file_overwrite(0, "B", 1) == MAPPED_FILE_OK); } END_WRITE;
    CHECK(status == MAPPED_FILE_OK && remove(path) == 0);
    return 0;
}
