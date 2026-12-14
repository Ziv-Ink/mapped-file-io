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
    mapped_file_status scope_status;
    MAPPED_FILE_READ(path, data, size, 0, scope_status) {
        if (visit) visit(data, size);
    } ON_ERROR {}
    return (int)scope_status;
}

EXPORT int plugin_patch(const char *path, uint8_t value)
{
    mapped_file_status scope_status;
    MAPPED_FILE_WRITE(path, scope_status) {
        mapped_file_overwrite(0, &value, 1);
    } END_WRITE;
    return (int)scope_status;
}

EXPORT int plugin_resize(const char *path)
{
    mapped_file_status scope_status;
    MAPPED_FILE_WRITE(path, scope_status) {
        mapped_file_insert(0, "abc", 3);
        mapped_file_erase(1, 1);
    } END_WRITE;
    return (int)scope_status;
}

EXPORT int plugin_early(const char *path)
{
    mapped_file_status scope_status;
    MAPPED_FILE_READ(path, data, size, 0, scope_status) {
        if (!size) EXIT(MAPPED_FILE_INVALID_ARGUMENT);
    } ON_ERROR {}
    return (int)scope_status;
}

// The POSIX fixture truncates a mapped page. Windows uses a controlled SEH
// record to test the filter and unwinding independently of storage hardware.
EXPORT int plugin_fault(const char *path)
{
    mapped_file_status scope_status;
    MAPPED_FILE_READ(path, data, size, 0, scope_status) {
#ifdef _WIN32
        ULONG_PTR args[] = {0, (ULONG_PTR)data, 0};
        RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
#else
        if (truncate(path, 0) == 0) (void)*(volatile const uint8_t *)data;
#endif
    } ON_ERROR {}
    return (int)scope_status;
}

EXPORT int plugin_atomic(const char *path)
{
    return (int)mapped_file_atomic_overwrite(path, 2, "1234", 4);
}

EXPORT int plugin_empty_write(const char *path)
{
    mapped_file_status scope_status;
    MAPPED_FILE_WRITE(path, scope_status) {
        break;
    } END_WRITE;
    return (int)scope_status;
}

EXPORT int plugin_control(const char *path)
{
    mapped_file_status first = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 0, first) { continue; } ON_ERROR {}
    if (first != MAPPED_FILE_OK) return (int)first;
    mapped_file_status second = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 0, second) { break; } ON_ERROR {}
    return (int)second;
}

#ifdef _WIN32
// Keep the catching frame separate so an unrelated fault has to unwind the read scope.
__declspec(noinline) static int raise_unrelated(const char *path)
{
    mapped_file_status scope_status;
    MAPPED_FILE_READ(path, data, size, 0, scope_status) {
        ULONG_PTR args[] = {0, (ULONG_PTR)data + size, 0};
        RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
    } ON_ERROR {}
    return (int)scope_status;
}

EXPORT int plugin_unrelated(const char *path)
{
    __try {
        mapped_file_status scope_status;
        MAPPED_FILE_READ(path, data, size, 0, scope_status) {
            ULONG_PTR args[] = {0, (ULONG_PTR)data + size, 0};
            RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
        } ON_ERROR {}
        return (int)scope_status;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return -1;
    }
}

EXPORT int plugin_unrelated_across_frame(const char *path)
{
    __try {
        return raise_unrelated(path);
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return -1;
    }
}
#endif

#ifdef _WIN32
EXPORT int plugin_erase_all(const char *path, size_t original_size)
{
    mapped_file_status scope_status;
    MAPPED_FILE_WRITE(path, scope_status) {
        mapped_file_erase(0, original_size);
    } END_WRITE;
    return (int)scope_status;
}
#endif
