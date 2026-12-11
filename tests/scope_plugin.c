#include "mapped_file_io.h"

#ifdef _WIN32
#include <windows.h>
#define EXPORT __declspec(dllexport)
#else
#include <unistd.h>
#define EXPORT __attribute__((visibility("default")))
#endif

typedef void (*observer)(const uint8_t *, size_t);

EXPORT int plugin_read(const char *path, observer visit)
{
    MAPPED_FILE_READ(path, result) {
        if (visit) visit(data, size);
    } MAPPED_FILE_END();
    return result;
}

EXPORT int plugin_patch(const char *path, uint8_t value)
{
    MAPPED_FILE_WRITE(path, result) {
        mapped_file_overwrite(0, &value, 1);
    } MAPPED_FILE_END();
    return result;
}

EXPORT int plugin_resize(const char *path)
{
    MAPPED_FILE_WRITE(path, result) {
        mapped_file_insert(0, "abc", 3);
        mapped_file_erase(1, 1);
    } MAPPED_FILE_END();
    return result;
}

EXPORT int plugin_early(const char *path)
{
    MAPPED_FILE_READ(path, result) {
        return size > 0 ? 0 : 1;
    } MAPPED_FILE_END();
    return result;
}

// The POSIX fixture truncates a mapped page. Windows uses a controlled SEH
// record to test the filter and unwinding independently of storage hardware.
EXPORT int plugin_fault(const char *path)
{
    MAPPED_FILE_READ(path, result) {
#ifdef _WIN32
        ULONG_PTR args[] = {0, (ULONG_PTR)data, 0};
        RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
#else
        if (truncate(path, 0) == 0) (void)*(volatile const uint8_t *)data;
#endif
    } MAPPED_FILE_END();
    return result;
}

EXPORT int plugin_atomic(const char *path)
{
    return mapped_file_atomic_overwrite(path, 2, "1234", 4);
}

EXPORT int plugin_empty_write(const char *path)
{
    MAPPED_FILE_WRITE(path, result) {
        break;
    } MAPPED_FILE_END();
    return result;
}

EXPORT int plugin_control(const char *path)
{
    MAPPED_FILE_READ(path, first) { continue; } MAPPED_FILE_END();
    if (first != MAPPED_FILE_OK) return first;
    MAPPED_FILE_READ(path, second) { goto finished; } MAPPED_FILE_END();
finished:
    return second;
}

#ifdef _WIN32
EXPORT int plugin_unrelated(const char *path)
{
    __try {
        MAPPED_FILE_READ(path, result) {
            // Exercise the native filter with an address outside the view.
            ULONG_PTR args[] = {0, (ULONG_PTR)data + size, 0};
            RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
        } MAPPED_FILE_END();
        return result;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return -1;
    }
}
#endif

#ifdef _WIN32
EXPORT int plugin_erase_all(const char *path, size_t original_size)
{
    MAPPED_FILE_WRITE(path, result) {
        mapped_file_erase(0, original_size);
    } MAPPED_FILE_END();
    return result;
}
#endif
