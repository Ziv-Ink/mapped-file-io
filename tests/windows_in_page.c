#include <stdlib.h>
#include <windows.h>
#include <initguid.h>
#include <virtdisk.h>

#include <stdio.h>
#include "mapped_file_io.h"

enum { file_size = 8 * 1024 * 1024, offset = file_size / 2 };
static volatile ULONG_PTR observed_address;
static volatile DWORD observed_code, io_status;

// Observe the native fault and leave recovery entirely to mapped_file_io.
static LONG CALLBACK observe(EXCEPTION_POINTERS *exception)
{
    const EXCEPTION_RECORD *record = exception->ExceptionRecord;
    if (record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR && record->NumberParameters >= 3 &&
        record->ExceptionInformation[0] == 0 && record->ExceptionInformation[1] == observed_address) {
        observed_code = record->ExceptionCode;
        io_status = (DWORD)record->ExceptionInformation[2];
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static DWORD reconnect(HANDLE disk, const wchar_t *path)
{
    DWORD error = DetachVirtualDisk(disk, 0, 0);
    if (error) return error;
    ATTACH_VIRTUAL_DISK_PARAMETERS parameters = {.Version = ATTACH_VIRTUAL_DISK_VERSION_1};
    error = AttachVirtualDisk(disk, nullptr, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER |
                              ATTACH_VIRTUAL_DISK_FLAG_PERMANENT_LIFETIME, 0, &parameters, nullptr);
    if (error) return error;
    for (int poll = 0; poll < 100; ++poll) {
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return ERROR_SUCCESS;
        Sleep(50);
    }
    return ERROR_TIMEOUT;
}

static int attempts, observed_byte;
static HANDLE volume;
static const wchar_t *target;

static mapped_file_status probe(const uint8_t *data, size_t size)
{
    if (size != file_size) return MAPPED_FILE_INVALID_ARGUMENT;
    observed_address = (ULONG_PTR)(data + offset);
    if (++attempts == 1 && reconnect(volume, target)) return MAPPED_FILE_IO_ERROR;
    observed_byte = *(const volatile uint8_t *)(data + offset);
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(probe);

static mapped_file_status caller(const uint8_t *data, size_t size)
{
    return data && size == file_size ? MAPPED_FILE_OK : MAPPED_FILE_INVALID_ARGUMENT;
}
MAPPED_READ_DEFINE_CALLBACK(caller);

static int exercise(HANDLE disk, const wchar_t *wide_path, const char *path, bool worker)
{
    volume = disk;
    target = wide_path;
    mapped_file *f;
    mapped_read_batch b = {0};
    if (mapped_file_open(&f, path, "mfio-unused.bak") ||
        (worker && MAPPED_READ_BATCH_ADD_CALLBACK(&b, caller)) ||
        MAPPED_READ_BATCH_ADD_CALLBACK(&b, probe)) return 1;
    mapped_file_status first = mapped_file_execute_read_batch(f, &b, 0, 2);
    printf("first=%d exception=%08lx io=%08lx\n", first, observed_code, io_status);
    if (!first || observed_code != EXCEPTION_IN_PAGE_ERROR || !io_status ||
        mapped_file_refresh(f) ||
        (worker && MAPPED_READ_BATCH_ADD_CALLBACK(&b, caller)) || MAPPED_READ_BATCH_ADD_CALLBACK(&b, probe) ||
        mapped_file_execute_read_batch(f, &b, 0, 2) || attempts != 2 || observed_byte != 'A') return 1;
    mapped_edit_batch edits = {0};
    if (mapped_edit_batch_add_overwrite(&edits, offset, "B", 1) || mapped_file_execute_edit_batch(f, &edits) ||
        (worker && MAPPED_READ_BATCH_ADD_CALLBACK(&b, caller)) || MAPPED_READ_BATCH_ADD_CALLBACK(&b, probe) ||
        mapped_file_execute_read_batch(f, &b, 0, 2) || observed_byte != 'B') return 1;
    mapped_edit_batch_free(&edits);
    mapped_read_batch_free(&b);
    mapped_file_close(f, true);
    return mapped_file_executor_shutdown() != MAPPED_FILE_OK;
}

int wmain(int argc, wchar_t **argv)
{
    char path[4 * MAX_PATH];
    if (argc != 4 || !WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, path, sizeof(path), nullptr, nullptr))
        return 1;
    VIRTUAL_STORAGE_TYPE type = {VIRTUAL_STORAGE_TYPE_DEVICE_VHD, VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT};
    OPEN_VIRTUAL_DISK_PARAMETERS open = {.Version = OPEN_VIRTUAL_DISK_VERSION_1, .Version1.RWDepth = 1};
    HANDLE disk;
    DWORD error = OpenVirtualDisk(&type, argv[1], VIRTUAL_DISK_ACCESS_DETACH |
                                  VIRTUAL_DISK_ACCESS_ATTACH_RW, 0, &open, &disk);
    if (error) {
        fprintf(stderr, "Opening the test VHD failed (%lu)\n", error);
        return 1;
    }
    // Let runtime handlers service their own faults before this test observer.
    void *observer = AddVectoredExceptionHandler(0, observe);
    int result = observer ? exercise(disk, argv[2], path, !wcscmp(argv[3], L"worker")) : 1;
    if (observer) RemoveVectoredExceptionHandler(observer);
    CloseHandle(disk);
    return result;
}
