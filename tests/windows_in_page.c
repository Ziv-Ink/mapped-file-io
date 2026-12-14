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

static int exercise(HANDLE disk, const wchar_t *wide_path, const char *path)
{
    volatile int attempts = 0, byte = -1;
    mapped_file_status read_status = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 1, read_status) {
        ++attempts;
        if (size != file_size) EXIT(MAPPED_FILE_IO_ERROR);
        observed_address = (ULONG_PTR)(data + offset);
        if (attempts == 1) {
            DWORD error = reconnect(disk, wide_path);
            if (error) {
                fprintf(stderr, "Reconnecting the test VHD failed (%lu)\n", error);
                EXIT(MAPPED_FILE_IO_ERROR);
            }
        }
        byte = *(const volatile uint8_t *)(data + offset);
    } ON_ERROR {}
    printf("pid=%lu attempts=%d exception=%08lx io_status=%08lx read=%d byte=%d\n",
           GetCurrentProcessId(), attempts, observed_code, io_status, read_status, byte);
    if (attempts != 2 || observed_code != EXCEPTION_IN_PAGE_ERROR || !io_status ||
        read_status != MAPPED_FILE_OK || byte != 'A') return 1;

    mapped_file_status write_status = MAPPED_FILE_OK;
    MAPPED_FILE_WRITE(path, write_status) {
        mapped_file_overwrite(offset, "B", 1);
    } END_WRITE;
    byte = -1;
    mapped_file_status verify_status = MAPPED_FILE_OK;
    MAPPED_FILE_READ(path, data, size, 0, verify_status) {
        if (size == file_size) byte = data[offset];
    } ON_ERROR {}
    printf("pid=%lu write=%d readback=%d byte=%d\n", GetCurrentProcessId(),
           write_status, verify_status, byte);
    return write_status != MAPPED_FILE_OK || verify_status != MAPPED_FILE_OK || byte != 'B';
}

int wmain(int argc, wchar_t **argv)
{
    char path[4 * MAX_PATH];
    if (argc != 3 || !WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, path, sizeof(path), nullptr, nullptr))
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
    int result = observer ? exercise(disk, argv[2], path) : 1;
    if (observer) RemoveVectoredExceptionHandler(observer);
    CloseHandle(disk);
    return result;
}
