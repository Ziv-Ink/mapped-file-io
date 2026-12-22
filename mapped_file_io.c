#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#else
#if !defined(__GNUC__) && !defined(__clang__)
#error "mapped_file_io POSIX requires a GNU-compatible C23 compiler"
#endif
#if defined(_FILE_OFFSET_BITS) && _FILE_OFFSET_BITS != 64
#error "mapped_file_io requires 64-bit file offsets"
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#elif defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#endif

#include "mapped_file_io.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <process.h>
#include <wchar.h>
#else
#include <limits.h>
#include <setjmp.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/dlext.h>
#endif
#if defined(__APPLE__)
#include <mach-o/loader.h>
#include <sys/ucontext.h>
#elif defined(__ELF__) && defined(__linux__)
#include <sys/auxv.h>
#else
#error "mapped_file_io requires supported Darwin or Linux/Android image discovery"
#endif
#endif

static_assert(sizeof(void *) == 8 && sizeof(size_t) == 8 && sizeof(ptrdiff_t) == 8,
              "mapped_file_io requires a 64-bit target");
#ifndef _WIN32
static_assert(sizeof(off_t) == 8, "mapped_file_io requires 64-bit off_t");
#if !defined(F_OFD_SETLK) || !defined(F_OFD_SETLKW)
#error "mapped_file_io requires POSIX OFD lock support"
#endif
#endif

//region Tuning

// Shared by Windows and POSIX. Participant counts include the caller.
enum {
    initial_batch_capacity = 1024, // bytes
    batch_growth_factor = 2,

    read_chunks_per_participant = 8,
    maximum_read_chunk_jobs = 64,

    maximum_retained_plan_bytes = 1024 * 1024,
    minimum_sort_edits = 64,

    write_workers = 4,
    minimum_parallel_write_bytes = 16 * 1024 * 1024,
    minimum_parallel_write_pages = 256,
    minimum_sparse_write_pieces = 256,
    sparse_page_divisor = 2 // Average bytes per touched page must be below half a page.
};

//endregion Tuning

static_assert(initial_batch_capacity > 0 && batch_growth_factor > 1);
static_assert(read_chunks_per_participant > 0 && maximum_read_chunk_jobs > 0);
static_assert(write_workers > 0 && minimum_parallel_write_pages > 0 && sparse_page_divisor > 0);

#ifdef MAPPED_FILE_TEST_HOOKS
extern bool mapped_file_test_fail(const char *point, size_t offset, size_t length);
#define TEST_FAIL(point, offset, length) mapped_file_test_fail(point, offset, length)
#else
#define TEST_FAIL(point, offset, length) false
#endif

typedef struct {
    uint64_t id[3];
    size_t size;
    int64_t seconds;
    uint32_t fraction;
    bool identified;
#ifndef _WIN32
    mode_t mode;
    uid_t owner;
    gid_t group;
    struct timespec changed_at;
#endif
} metadata;

typedef struct {
    metadata baseline; // Last accepted metadata stays fixed until confirmation.
    intptr_t file;
    uint8_t *bytes;
    size_t mapped_size;
    bool writable, view_writable;
} entry;

#ifdef _WIN32
typedef SRWLOCK mutex;
typedef CONDITION_VARIABLE condition;
typedef HANDLE worker_handle;
#define NATIVE_THREAD_LOCAL __declspec(thread)
#define LOCK_INITIALIZER SRWLOCK_INIT
#define COND_INITIALIZER CONDITION_VARIABLE_INIT
typedef struct {
    PTP_WAIT wait;
    HANDLE handle;
    OVERLAPPED io;
    REQUEST_OPLOCK_INPUT_BUFFER request;
    REQUEST_OPLOCK_OUTPUT_BUFFER reply;
    DWORD error;
} idle_view;
typedef struct { bool unused; } signal_guard;
typedef struct { bool unused; } backup_guard;
#else
typedef pthread_mutex_t mutex;
typedef pthread_cond_t condition;
typedef pthread_t worker_handle;
#define NATIVE_THREAD_LOCAL thread_local
#define LOCK_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#define COND_INITIALIZER PTHREAD_COND_INITIALIZER
typedef struct { bool unused; } idle_view;
typedef struct {
    struct sigaction previous;
    bool locked, installed;
} signal_guard;
typedef struct {
    int directory;
    const char *leaf;
} backup_guard;
typedef struct {
    int fd;
    char *path;
    metadata id;
} signal_files;
#endif

enum file_state { current_file, refresh_required };

typedef struct {
    entry view;
    backup_guard guard;
    bool valid, failed;
    // Preserve the primary write error. Report a second cleanup failure on close.
    uint32_t deferred_cleanup_error;
    // Only populated during the first write over an existing backup.
    intptr_t previous;
    metadata previous_version;
    char *pending;
} staging_file;

enum access_mode { attributes, readable, writable };
#ifndef _WIN32
typedef struct {
    metadata seen;
    uid_t user;
    gid_t group;
    enum access_mode mode;
} access_snapshot;
#endif

struct mapped_file {
#ifndef _WIN32
    access_snapshot validation;
#endif
    char *path, *backup;
    entry cached;
    staging_file staging;
    metadata write_version, synchronized_source;
    enum file_state state;
    bool write_stale, rebuild_stage;
    void *plan_scratch;
    size_t plan_capacity;
    idle_view idle;
};

enum edit_kind { overwrite, insert, erase };
typedef struct {
    size_t source, dest, count;
    const uint8_t *payload;
} write_piece;
typedef struct {
    write_piece *pieces;
    void *allocation;
    size_t count, size;
} write_plan;
static bool same_identity(const metadata *a, const metadata *b)
{
    return memcmp(a->id, b->id, sizeof a->id) == 0;
}

static bool same_time(const metadata *a, const metadata *b)
{
    return a->seconds == b->seconds && a->fraction == b->fraction;
}

static bool same_version(const metadata *a, const metadata *b)
{
    return same_identity(a, b) && a->size == b->size && same_time(a, b);
}

typedef struct {
    mapped_read_callback invoke;
    size_t args_from_end;
} read_job;

typedef struct {
    enum edit_kind kind;
    size_t at, count, payload_from_end;
} edit_record;

#if defined(_MSC_VER) && !defined(__clang__)
// The MSVC C frontend omits max_align_t. Its fundamental scalar
// types on the supported Windows target align to at most eight bytes.
enum { batch_alignment = alignof(long double) };
#else
enum { batch_alignment = alignof(max_align_t) };
#endif

// The allocation continues past the header: aligned records grow forward,
// and copied bytes grow backward. No record contains an interior pointer.
typedef struct mapped_batch_arena {
    size_t capacity, used, count;
} batch_arena;

static_assert(sizeof(batch_arena) % alignof(read_job) == 0);
static_assert(sizeof(batch_arena) % alignof(edit_record) == 0);

static const void *batch_bytes(const batch_arena *arena, size_t from_end)
{
    return from_end ? (const uint8_t *)arena + (arena->capacity - from_end) : nullptr;
}

typedef enum { reading, editing, patching } operation_kind;
typedef enum { untouched, uncertain, incomplete, published } publication_state;
typedef struct {
    mapped_file *object;
    operation_kind kind;
    size_t expected_size;
    batch_arena *batch;
    batch_arena **return_arena;
    size_t thread_count;
    write_plan plan;
    // Disjoint intervals in destination order, valid across both phases.
    size_t cuts[write_workers + 1], first_piece[write_workers];
    bool copying, into_backup;
    size_t offset, count;
    uint8_t patch[8];
    size_t begin, end;
    unsigned width;
    metadata initial;
    signal_guard guard;
    bool locked, backup_locked, backup_started, validated;
    bool faulted, callback_failed, cleanup_failed;
    // Record completed source work separately from a store which may fault.
    volatile publication_state publication;
    // The queue mutex publishes work and protects pending and the first
    // error. Readers claim disjoint ranges and poll status without it.
    size_t pending, read_chunk;
    atomic_size_t next;
    _Atomic(mapped_file_status) status;
    uint32_t error;
} operation;

#ifndef _WIN32
typedef struct {
    _Atomic(pthread_t) owner;
    _Atomic(sigjmp_buf *) env;
    _Atomic(uintptr_t) base, length, second_base, second_length;
} checkpoint_slot;
#endif

typedef struct {
    condition wake;
    operation *job;
    size_t index;
    uint64_t generation;
    worker_handle thread;
    bool retire;
#ifndef _WIN32
    checkpoint_slot slot;
#endif
} worker;

static mutex gate = LOCK_INITIALIZER, queue = LOCK_INITIALIZER;
static condition changed = COND_INITIALIZER;
// Workers sleep on their own condition variables. Grow only the pointer
// table so neither the thread argument nor a live condition variable moves.
static worker **workers;
static size_t started, ready;
static bool poisoned;
static uint32_t startup_error;
static NATIVE_THREAD_LOCAL bool inside;

static void perform(operation *op, size_t index);
static void report_fault(operation *op);
static void acknowledge(operation *op);
static bool claim_work(worker *w, uint64_t *seen);
static void worker_ready(uint32_t error);
static void execute(operation *op);
static void finish(operation *op, bool abnormal);
static mapped_file_status native_io_status(uint32_t error);
static mapped_file_status leave(int old, mapped_file_status result, uint32_t error);
static mapped_file_status leave_execution(const operation *op, int old,
                                          mapped_file_status result, uint32_t error);

// Windows backend
#ifdef _WIN32
static uint32_t data_lock(intptr_t file, bool acquire, bool write)
{
    OVERLAPPED range = {0};
    BOOL ok = acquire ? LockFileEx((HANDLE)file, write ? LOCKFILE_EXCLUSIVE_LOCK : 0, 0, MAXDWORD, MAXDWORD, &range)
                      : UnlockFileEx((HANDLE)file, 0, MAXDWORD, MAXDWORD, &range);
    return ok ? 0 : GetLastError();
}

static uint32_t lock_backup(intptr_t file)
{
    OVERLAPPED range = {0};
    return LockFileEx((HANDLE)file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                      0, MAXDWORD, MAXDWORD, &range) ? 0 : GetLastError();
}

static uint32_t memory_error(void) { return ERROR_OUTOFMEMORY; }
static uint32_t native_error(void) { return GetLastError(); }
static void restore_error(uint32_t error) { SetLastError(error); }
static uint32_t close_native(intptr_t file)
{
    return CloseHandle((HANDLE)file) ? 0 : GetLastError();
}

static uint32_t wide_path(const char *path, wchar_t **wide)
{
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, nullptr, 0);
    if (!count) return GetLastError();
    *wide = malloc((size_t)count * sizeof(wchar_t));
    if (!*wide) return memory_error();
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, *wide, count)) return 0;
    DWORD error = GetLastError();
    free(*wide);
    return error;
}

static uint32_t path_key(const char *path, char **key)
{
    wchar_t *wide;
    DWORD error = wide_path(path, &wide);
    if (error) return error;
    DWORD cap = GetFullPathNameW(wide, 0, nullptr, nullptr);
    wchar_t *full = cap ? malloc((size_t)cap * sizeof(*full)) : nullptr;
    if (!cap) error = GetLastError();
    else if (!full) error = memory_error();
    else {
        DWORD n = GetFullPathNameW(wide, cap, full, nullptr);
        if (!n || n >= cap) error = n ? ERROR_INSUFFICIENT_BUFFER : GetLastError();
        else {
            int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, full, -1, nullptr, 0, nullptr, nullptr);
            if (!length) error = GetLastError();
            else if (!(*key = malloc((size_t)length))) error = memory_error();
            else if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, full, -1, *key, length, nullptr, nullptr)) {
                error = GetLastError();
                free(*key);
                *key = nullptr;
            }
        }
    }
    free(full);
    free(wide);
    return error;
}

static uint32_t handle_metadata(HANDLE h, metadata *out)
{
    out->identified = false;
    FILE_ID_INFO id;
    if (!GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof id)) return GetLastError();
    out->id[0] = id.VolumeSerialNumber;
    memcpy(out->id + 1, id.FileId.Identifier, sizeof id.FileId.Identifier);
    out->identified = true;

    BY_HANDLE_FILE_INFORMATION st;
    if (!GetFileInformationByHandle(h, &st)) return GetLastError();
    if ((st.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || GetFileType(h) != FILE_TYPE_DISK)
        return ERROR_INVALID_DATA;
    uint64_t size = (uint64_t)st.nFileSizeHigh << 32 | st.nFileSizeLow;
    if (size > PTRDIFF_MAX) return ERROR_FILE_TOO_LARGE;
    out->size = (size_t)size;
    out->seconds = st.ftLastWriteTime.dwHighDateTime;
    out->fraction = st.ftLastWriteTime.dwLowDateTime;
    return 0;
}

static uint32_t open_native(const char *path, enum access_mode mode, intptr_t *file, metadata *out)
{
    out->identified = false;
    wchar_t *wide;
    DWORD error = wide_path(path, &wide);
    if (error) return error;
    DWORD access = mode == attributes ? FILE_READ_ATTRIBUTES : GENERIC_READ;
    if (mode == writable) access |= GENERIC_WRITE;
    DWORD flags = mode == attributes ? FILE_FLAG_BACKUP_SEMANTICS : 0;
    HANDLE h = CreateFileW(wide, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) error = GetLastError();
    free(wide);
    if (error) return error;
    error = handle_metadata(h, out);
    if (!error) { *file = (intptr_t)h; return 0; }
    CloseHandle(h);
    return error;
}

static uint32_t inspect_path(const char *path, metadata *out)
{
    intptr_t opened;
    uint32_t error = open_native(path, attributes, &opened, out);
    if (!error) close_native(opened);
    return error;
}

static uint32_t map_native(entry *e, size_t length)
{
    if (!length) return 0;
    HANDLE section = CreateFileMappingW((HANDLE)e->file, nullptr, e->writable ? PAGE_READWRITE : PAGE_READONLY,
                                        0, 0, nullptr);
    if (!section) return GetLastError();
    e->bytes = MapViewOfFile(section, e->writable ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, length);
    DWORD error = e->bytes ? 0 : GetLastError();
    if (!error) {
        e->mapped_size = length;
        e->view_writable = e->writable;
    }
    CloseHandle(section); // The view keeps the section alive until unmap.
    return error;
}

static uint32_t unmap_native(entry *e)
{
    if (e->bytes && !UnmapViewOfFile(e->bytes)) return GetLastError();
    e->bytes = nullptr;
    e->mapped_size = 0;
    e->view_writable = false;
    return 0;
}

static uint32_t resize_native(entry *e, size_t size)
{
    FILE_END_OF_FILE_INFO extent = {0};
    extent.EndOfFile.QuadPart = (LONGLONG)size;
    return SetFileInformationByHandle((HANDLE)e->file, FileEndOfFileInfo, &extent, sizeof extent)
        ? 0 : GetLastError();
}

static size_t native_page_size(void)
{
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
}

static uint32_t flush_view_native(uint8_t *bytes, size_t length)
{
    return FlushViewOfFile(bytes, length) ? 0 : GetLastError();
}

static uint32_t sync_native(const entry *e)
{
    FILETIME time;
    GetSystemTimeAsFileTime(&time);
    if (!SetFileTime((HANDLE)e->file, nullptr, nullptr, &time) || !FlushFileBuffers((HANDLE)e->file))
        return GetLastError();
    return 0;
}

static bool atomic_supported(unsigned width) { return width == 4 || sizeof(void *) == 8; }
static void atomic_native(entry *e, size_t at, unsigned width, const void *src)
{
    void *p = e->bytes + at;
    if (width == 4) {
        LONG word;
        memcpy(&word, src, sizeof word);
        InterlockedExchange((volatile LONG *)p, word);
    } else {
        LONG64 word;
        memcpy(&word, src, sizeof word);
        InterlockedExchange64((volatile LONG64 *)p, word);
    }
}
// Windows prevents truncation while a view exists. A read/handle oplock
// on a separate handle lets us unmap before a conflicting open proceeds.
// Never acquire the execution gate here. Another object may hold it while
// waiting for this callback to let its open proceed.
static void CALLBACK release_idle(PTP_CALLBACK_INSTANCE instance, void *context,
                                  PTP_WAIT wait, TP_WAIT_RESULT result)
{
    (void)instance;
    (void)wait;
    (void)result;
    mapped_file *f = context;
    f->idle.error = unmap_native(&f->cached);
    CloseHandle(f->idle.handle);
    f->idle.handle = nullptr;
}

static uint32_t resume_read(mapped_file *f)
{
    if (!f->idle.wait) return 0;
    SetThreadpoolWait(f->idle.wait, nullptr, nullptr);
    WaitForThreadpoolWaitCallbacks(f->idle.wait, TRUE);
    if (f->idle.handle) {
        // Drain the pending I/O before reusing its buffers. A break may have
        // beaten cancellation, in which case the opener still needs the view gone.
        DWORD count;
        CancelIoEx(f->idle.handle, &f->idle.io);
        if (GetOverlappedResult(f->idle.handle, &f->idle.io, &count, TRUE) ||
            GetLastError() != ERROR_OPERATION_ABORTED)
            f->idle.error = unmap_native(&f->cached);
        CloseHandle(f->idle.handle);
        f->idle.handle = nullptr;
    }
    DWORD error = f->idle.error;
    f->idle.error = 0;
    if (error) f->state = refresh_required;
    return error;
}

static HANDLE reserve_read(mapped_file *f)
{
    // Reserve before unlocking. An already-open writer makes this fail,
    // so its waiting lock cannot be granted until we have unmapped.
    if (!f->idle.wait) f->idle.wait = CreateThreadpoolWait(release_idle, f, nullptr);
    if (!f->idle.io.hEvent) f->idle.io.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!f->idle.wait || !f->idle.io.hEvent) return INVALID_HANDLE_VALUE;
    wchar_t *path;
    if (wide_path(f->path, &path)) return INVALID_HANDLE_VALUE;
    CREATEFILE2_EXTENDED_PARAMETERS params = {
        .dwSize = sizeof params, .dwFileFlags = FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REQUIRING_OPLOCK
    };
    HANDLE h = CreateFile2(path, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, &params);
    free(path);
    return h;
}

static bool retain_read(mapped_file *f, HANDLE h)
{
    // An RH oplock cannot be granted while the byte-range lock is held.
    // OPEN_REQUIRING_OPLOCK holds conflicting opens through this handoff.
    f->idle.io = (OVERLAPPED){.hEvent = f->idle.io.hEvent};
    f->idle.request = (REQUEST_OPLOCK_INPUT_BUFFER){
        REQUEST_OPLOCK_CURRENT_VERSION, sizeof f->idle.request,
        OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE, REQUEST_OPLOCK_INPUT_FLAG_REQUEST
    };
    f->idle.reply = (REQUEST_OPLOCK_OUTPUT_BUFFER){
        .StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION, .StructureLength = sizeof f->idle.reply
    };
    DWORD count;
    if (DeviceIoControl(h, FSCTL_REQUEST_OPLOCK, &f->idle.request, sizeof f->idle.request,
                        &f->idle.reply, sizeof f->idle.reply, &count, &f->idle.io) ||
        GetLastError() != ERROR_IO_PENDING) {
        CloseHandle(h);
        return false;
    }
    f->idle.handle = h;
    metadata actual = {0};
    if (handle_metadata(h, &actual) || !same_identity(&actual, &f->cached.baseline)) {
        (void)resume_read(f);
        return false;
    }
    SetThreadpoolWait(f->idle.wait, f->idle.io.hEvent, nullptr);
    return true;
}
static uint32_t inspect_backup_handle(HANDLE h, metadata *out)
{
    BY_HANDLE_FILE_INFORMATION st;
    if (!GetFileInformationByHandle(h, &st)) return GetLastError();
    if ((st.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        st.nNumberOfLinks != 1) return ERROR_INVALID_DATA;
    return handle_metadata(h, out);
}

static uint32_t open_backup_path(const char *path, bool remove, HANDLE *out, metadata *info)
{
    wchar_t *wide;
    uint32_t error = wide_path(path, &wide);
    if (error) return error;
    DWORD access = FILE_READ_ATTRIBUTES | (remove ? DELETE | GENERIC_READ | GENERIC_WRITE : 0);
    HANDLE h = CreateFileW(wide, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) error = GetLastError();
    free(wide);
    if (error) return error;
    error = inspect_backup_handle(h, info);
    if (error) CloseHandle(h);
    else *out = h;
    return error;
}

static uint32_t inspect_backup_path(const char *path, metadata *info)
{
    HANDLE h;
    uint32_t error = open_backup_path(path, false, &h, info);
    return error ? error : close_native((intptr_t)h);
}

static uint32_t delete_backup_handle(HANDLE h)
{
    FILE_DISPOSITION_INFO info = {.DeleteFile = TRUE};
    return SetFileInformationByHandle(h, FileDispositionInfo, &info, sizeof info) ? 0 : GetLastError();
}

static uint32_t prepare_backup(mapped_file *f)
{
    HANDLE previous;
    staging_file *b = &f->staging;
    uint32_t error = open_backup_path(f->backup, true, &previous, &b->previous_version);
    if (error == ERROR_FILE_NOT_FOUND) return 0;
    if (error) return error;
    b->previous = (intptr_t)previous;
    if (same_identity(&b->previous_version, &f->cached.baseline)) return ERROR_INVALID_DATA;
    return lock_backup(b->previous);
}

static uint32_t create_backup_native(staging_file *b, const char *path)
{
    wchar_t *wide;
    uint32_t error = wide_path(path, &wide);
    if (error) return error;
    HANDLE h = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) error = GetLastError();
    free(wide);
    if (error) return error;
    b->view.file = (intptr_t)h;
    return inspect_backup_handle(h, &b->view.baseline);
}

static bool name_taken(uint32_t error) { return error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS; }

static uint32_t replace_backup_native(mapped_file *f)
{
    staging_file *b = &f->staging;
    wchar_t *from, *to;
    uint32_t error = wide_path(b->pending, &from);
    if (error) return error;
    error = wide_path(f->backup, &to);
    if (!error) {
        // Windows requires the destination handle closed for replacement.
        error = close_native(b->previous);
        b->previous = -1;
        if (!error && !MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            error = GetLastError();
        free(to);
    }
    free(from);
    return error;
}

static uint32_t delete_named_backup(const char *path, const metadata *expected, bool check_version)
{
    HANDLE h;
    metadata actual = {0};
    uint32_t error = open_backup_path(path, true, &h, &actual);
    if (error) return error;
    bool matches = check_version ? same_version(&actual, expected) : same_identity(&actual, expected);
    error = matches ? delete_backup_handle(h) : ERROR_INVALID_DATA;
    uint32_t close_error = close_native((intptr_t)h);
    return error ? error : close_error;
}

static uint32_t discard_pending(const staging_file *b)
{
    return delete_named_backup(b->pending, &b->view.baseline, false);
}

static uint32_t delete_backup_native(const mapped_file *f)
{
    return delete_named_backup(f->backup, &f->staging.view.baseline, true);
}
static int filter_fault(const EXCEPTION_POINTERS *exception, const entry *e)
{
    const EXCEPTION_RECORD *record = exception->ExceptionRecord;
    if (record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR && record->NumberParameters >= 3 &&
        e->bytes && record->ExceptionInformation[1] - (uintptr_t)e->bytes < e->mapped_size)
        return EXCEPTION_EXECUTE_HANDLER;
    return EXCEPTION_CONTINUE_SEARCH;
}
static uint32_t io_error(void) { return ERROR_WRITE_FAULT; }
static bool missing_path(uint32_t error) { return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND; }
static uint32_t metadata_of(intptr_t file, metadata *out) { return handle_metadata((HANDLE)file, out); }
static void lock(mutex *m) { AcquireSRWLockExclusive(m); }
static void unlock(mutex *m) { ReleaseSRWLockExclusive(m); }
static void wait_for(condition *c, mutex *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static void notify(condition *c) { WakeConditionVariable(c); }
static int disable_cancel(void) { return 0; }
static void restore_cancel(int old) { (void)old; }
mapped_file_status mapped_file_executor_set_lock_path(const char *path)
{
    if (inside) return MAPPED_FILE_NESTED;
    return path && *path ? MAPPED_FILE_OK : MAPPED_FILE_INVALID_ARGUMENT;
}

mapped_file_status mapped_file_executor_set_single_instance(void)
{
    return inside ? MAPPED_FILE_NESTED : MAPPED_FILE_OK;
}

static mapped_file_status prepare_signal(const operation *request, uint32_t *error)
{
    (void)request; (void)error;
    return MAPPED_FILE_OK;
}

static uint32_t stop_signal(void) { return 0; }
static bool reserved_file(const metadata *m) { (void)m; return false; }
static uint32_t acquire_signal(operation *op) { (void)op; return 0; }
static uint32_t install_handler(operation *op) { (void)op; return 0; }
static uint32_t restore_handler(operation *op) { (void)op; return 0; }
static uint32_t release_signal(operation *op) { (void)op; return 0; }
static void publish_range(size_t index, const entry *e) { (void)index; (void)e; }
static void publish_second(size_t index, const entry *e) { (void)index; (void)e; }
static void publish_workers(worker **table) { (void)table; }
static void init_backup(staging_file *b) { (void)b; }
static uint32_t close_backup_guard(staging_file *b) { (void)b; return 0; }
static uint32_t sync_backup(const staging_file *b) { (void)b; return 0; }
static bool keep_write_view(void) { return false; }
static bool need_source_upgrade(const entry *e, bool write) { return e->writable != write; }
static uint32_t protect_source_view(entry *e, bool write) { (void)e; (void)write; return 0; }

static bool absolute_backup(const char *name)
{
    return *name == '/' || *name == '\\' ||
           (name[1] == ':' && (name[2] == '/' || name[2] == '\\'));
}

static bool valid_backup(const char *name)
{
    return !strchr(name + (name[1] == ':' && absolute_backup(name) ? 2 : 0), ':');
}

static const char *last_separator(const char *path)
{
    const char *slash = strrchr(path, '/'), *backslash = strrchr(path, '\\');
    return backslash && (!slash || backslash > slash) ? backslash : slash;
}

static void destroy_idle(mapped_file *f)
{
    if (f->idle.wait) CloseThreadpoolWait(f->idle.wait);
    if (f->idle.io.hEvent) CloseHandle(f->idle.io.hEvent);
}

static uint32_t retire_view(operation *op, bool keep)
{
    mapped_file *f = op->object;
    entry *e = &f->cached;
    HANDLE idle = keep && e->bytes ? reserve_read(f) : INVALID_HANDLE_VALUE;
    uint32_t error = 0;
    if (idle == INVALID_HANDLE_VALUE && e->bytes)
        error = TEST_FAIL("source_unmap", 0, e->mapped_size) ? io_error() : unmap_native(e);
    if (op->locked) {
        uint32_t rc = TEST_FAIL("source_unlock", 0, 0) ? io_error() : data_lock(e->file, false, op->kind != reading);
        if (rc) { close_native(e->file); e->file = -1; }
        if (idle != INVALID_HANDLE_VALUE) {
            if (rc) CloseHandle(idle);
            if (rc || !retain_read(f, idle)) {
                uint32_t unmap_error = unmap_native(e);
                if (!error) error = unmap_error;
            }
        }
        if (!error) error = rc;
        if (!error && op->kind == reading) (void)TEST_FAIL("read_unlocked", 0, 0);
    }
    return error;
}

static void guarded(operation *op, size_t index)
{
    __try {
        perform(op, index);
    } __except (filter_fault(GetExceptionInformation(), &op->object->cached) == EXCEPTION_EXECUTE_HANDLER ||
                (op->kind != reading && filter_fault(GetExceptionInformation(), &op->object->staging.view)
                                          == EXCEPTION_EXECUTE_HANDLER)
                ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        report_fault(op);
    }
}

static unsigned __stdcall worker_main(void *ptr)
{
    worker *w = ptr;
    uint64_t seen = 0;
    (void)worker_ready(0);
    while (claim_work(w, &seen)) {
        operation *op = w->job;
        __try {
            guarded(op, w->index);
        } __finally {
            acknowledge(op);
        }
    }
    return 0;
}

static uint32_t start_worker(worker *w)
{
    InitializeConditionVariable(&w->wake);
    w->thread = (HANDLE)_beginthreadex(nullptr, 0, worker_main, w, 0, nullptr);
    return w->thread ? 0 : ERROR_NOT_ENOUGH_MEMORY;
}

static uint32_t join_worker(worker *w)
{
    return WaitForSingleObject(w->thread, INFINITE) == WAIT_OBJECT_0 && CloseHandle(w->thread)
        ? 0 : GetLastError();
}

static void attempt(operation *op, int old)
{
    __try {
        execute(op);
    } __finally {
        bool abnormal = AbnormalTermination() != 0;
        finish(op, abnormal);
        if (abnormal) (void)leave_execution(op, old, op->status, op->error);
    }
}

static uint32_t check_caller(void) { return 0; }

#endif

// POSIX backend
#ifndef _WIN32
static uint32_t native_error(void)
{
    int error = errno;
    return error ? (uint32_t)error : EIO;
}

static uint32_t data_lock(intptr_t file, bool acquire, bool write)
{
    int rc;
    do {
        struct flock range = {.l_type = acquire ? (write ? F_WRLCK : F_RDLCK) : F_UNLCK, .l_whence = SEEK_SET};
        rc = fcntl((int)file, acquire ? F_OFD_SETLKW : F_OFD_SETLK, &range);
    } while (rc < 0 && errno == EINTR);
    return rc == 0 ? 0 : native_error();
}

static uint32_t lock_backup(intptr_t file)
{
    struct flock range = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int rc;
    do { rc = fcntl((int)file, F_OFD_SETLK, &range); } while (rc < 0 && errno == EINTR);
    return rc == 0 ? 0 : native_error();
}

static uint32_t memory_error(void) { return ENOMEM; }
static void restore_error(uint32_t error) { errno = (int)error; }
static uint32_t close_native(intptr_t file)
{
    return close((int)file) == 0 ? 0 : native_error();
}

static uint32_t path_key(const char *path, char **key)
{
    if (*path == '/') {
        *key = strdup(path);
        return *key ? 0 : ENOMEM;
    }
    char *cwd = getcwd(nullptr, 0);
    if (!cwd) return native_error();
    size_t dir = strlen(cwd), name = strlen(path);
    *key = malloc(dir + 1 + name + 1);
    if (*key) {
        memcpy(*key, cwd, dir);
        (*key)[dir] = '/';
        memcpy(*key + dir + 1, path, name + 1);
    }
    free(cwd);
    return *key ? 0 : ENOMEM;
}

static uint32_t from_stat(const struct stat *st, metadata *out)
{
    out->id[0] = (uint64_t)st->st_dev;
    out->id[1] = (uint64_t)st->st_ino;
    out->id[2] = 0;
    out->identified = true;
    if (!S_ISREG(st->st_mode)) return EINVAL;
    if (st->st_size < 0 || (uintmax_t)st->st_size > PTRDIFF_MAX) return EOVERFLOW;
#if defined(__APPLE__)
    out->changed_at = st->st_ctimespec;
    struct timespec time = st->st_mtimespec;
#else
    out->changed_at = st->st_ctim;
    struct timespec time = st->st_mtim;
#endif
    out->mode = st->st_mode;
    out->owner = st->st_uid;
    out->group = st->st_gid;
    out->size = (size_t)st->st_size;
    out->seconds = time.tv_sec;
    out->fraction = (uint32_t)time.tv_nsec;
    return 0;
}

static uint32_t open_native(const char *path, enum access_mode mode, intptr_t *file, metadata *out)
{
    out->identified = false;
    int fd;
    do {
        fd = open(path, (mode == writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NONBLOCK);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return native_error();
    struct stat st;
    uint32_t error = fstat(fd, &st) == 0 ? from_stat(&st, out) : native_error();
    if (error) close(fd);
    else *file = fd;
    return error;
}

static uint32_t inspect_path(const char *path, metadata *out)
{
    out->identified = false;
    struct stat st;
    return stat(path, &st) == 0 ? from_stat(&st, out) : native_error();
}

static uint32_t map_native(entry *e, size_t length)
{
    if (!length) return 0;
    void *p = mmap(nullptr, length, PROT_READ | (e->writable ? PROT_WRITE : 0),
                   MAP_SHARED, (int)e->file, 0);
    if (p == MAP_FAILED) return native_error();
    e->bytes = p;
    e->mapped_size = length;
    e->view_writable = e->writable;
    return 0;
}

static uint32_t unmap_native(entry *e)
{
    if (e->bytes && munmap(e->bytes, e->mapped_size) != 0) return native_error();
    e->bytes = nullptr;
    e->mapped_size = 0;
    e->view_writable = false;
    return 0;
}

static uint32_t resize_native(entry *e, size_t size)
{
    // A failed POSIX ftruncate leaves the file unaffected.
    return ftruncate((int)e->file, (off_t)size) == 0 ? 0 : native_error();
}

static uint32_t sync_file(int fd)
{
    int result;
    do { result = fsync(fd); } while (result && errno == EINTR);
    return result ? native_error() : 0;
}

static size_t native_page_size(void)
{
    long size = sysconf(_SC_PAGESIZE);
    return size > 0 ? (size_t)size : 0;
}

static uint32_t flush_view_native(uint8_t *bytes, size_t length)
{
    return msync(bytes, length, MS_SYNC) == 0 ? 0 : native_error();
}

static uint32_t sync_native(const entry *e)
{
    return sync_file((int)e->file);
}

static bool atomic_supported(unsigned width)
{
    return width == 4 ? __atomic_always_lock_free(4, nullptr) : __atomic_always_lock_free(8, nullptr);
}

static void atomic_native(entry *e, size_t at, unsigned width, const void *src)
{
    void *p = e->bytes + at;
    if (width == 4) {
        uint32_t word;
        memcpy(&word, src, sizeof word);
        __atomic_store_n((uint32_t *)p, word, __ATOMIC_RELAXED);
    } else {
        uint64_t word;
        memcpy(&word, src, sizeof word);
        __atomic_store_n((uint64_t *)p, word, __ATOMIC_RELAXED);
    }
}

static checkpoint_slot caller_slot;
static _Atomic(worker **) fault_workers;
static _Atomic(size_t) fault_scans;

static checkpoint_slot *slot_for(size_t index)
{
    return index ? &workers[index - 1]->slot : &caller_slot;
}

// A signal on another thread may still be inspecting the old table after
// sigaction restores the previous handler. Replace the immutable table
// first, then drain those scans before freeing any reachable storage.
// Both sides use sequential consistency for the pointer/count handshake.
static void publish_workers(worker **table)
{
    atomic_store(&fault_workers, table);
    while (atomic_load(&fault_scans)) sched_yield();
}

static bool synchronous_fault(int code, [[maybe_unused]] void *context)
{
#ifdef __APPLE__
    // Darwin may report software-delivered SIGBUS with BUS_ADRALN. Confirm
    // the saved exception was a memory fault before using a checkpoint.
    const ucontext_t *uc = context;
    if (!uc || !uc->uc_mcontext) return false;
#if defined(__aarch64__)
    unsigned ec = uc->uc_mcontext->__es.__esr >> 26;
    if (ec != 0x20 && ec != 0x21 && ec != 0x22 &&
        ec != 0x24 && ec != 0x25 && ec != 0x26) return false;
#elif defined(__x86_64__)
    unsigned trap = uc->uc_mcontext->__es.__trapno;
    if (trap != 14 && trap != 17 && trap != 13) return false;
#else
#error Unsupported Darwin exception context
#endif
#endif
    switch (code) {
    case BUS_ADRALN:
    case BUS_ADRERR:
    case BUS_OBJERR:
#ifdef BUS_MCEERR_AR
    case BUS_MCEERR_AR:
#endif
        return true;
    default:
        return false;
    }
}

#if defined(__ANDROID__) && defined(__LP64__)
#include <elf.h>
typedef void (*crash_handler)(int, siginfo_t *, void *);
static _Atomic(crash_handler) android_crash_handler;

/* Android's debuggerd handler lives in the system ELF interpreter, which
 * Bionic may not report through dladdr(). Application handlers are separate. */
static bool android_system_handler(const struct sigaction *action)
{
    if (!atomic_is_lock_free(&android_crash_handler)) return false;
    if (action->sa_handler == SIG_IGN || (action->sa_flags & SA_SIGINFO) == 0 ||
        ((unsigned)action->sa_flags & (unsigned)SA_RESETHAND) != 0) {
        return false;
    }
    const uintptr_t base = getauxval(AT_BASE);
    const uintptr_t address = (uintptr_t)action->sa_sigaction;
    if (base == 0 || address < base) {
        return false;
    }
    const Elf64_Ehdr *header = (const Elf64_Ehdr *)base;
    if (memcmp(header->e_ident, ELFMAG, SELFMAG) != 0 ||
        header->e_ident[EI_CLASS] != ELFCLASS64 || header->e_phentsize != sizeof(Elf64_Phdr)) {
        return false;
    }
    const Elf64_Phdr *segments = (const Elf64_Phdr *)(base + header->e_phoff);
    const uintptr_t offset = address - base;
    for (size_t index = 0; index < header->e_phnum; ++index) {
        const Elf64_Phdr *segment = &segments[index];
        if (segment->p_type == PT_LOAD && (segment->p_flags & PF_X) != 0 &&
            offset >= segment->p_vaddr && offset - segment->p_vaddr < segment->p_memsz) {
            return true;
        }
    }
    return false;
}
#endif

static void dispatch(int signo, siginfo_t *info, void *context)
{
    int saved_errno = errno;
    if (info && synchronous_fault(info->si_code, context)) {
        pthread_t self = pthread_self();
        // No allocation, locks or lazy TLS in the signal handler. Drop
        // the scan reference before jumping or forwarding the signal.
        atomic_fetch_add(&fault_scans, 1);
        worker **table = atomic_load(&fault_workers);
        checkpoint_slot *slot = &caller_slot;
        sigjmp_buf *target = nullptr;
        for (;;) {
            if (atomic_load_explicit(&slot->owner, memory_order_relaxed) == self) {
                sigjmp_buf *env = atomic_load_explicit(&slot->env, memory_order_acquire);
                uintptr_t base = atomic_load_explicit(&slot->base, memory_order_relaxed);
                uintptr_t length = atomic_load_explicit(&slot->length, memory_order_relaxed);
                uintptr_t fault = (uintptr_t)info->si_addr;
                if (env && (fault - base < length ||
                    fault - atomic_load_explicit(&slot->second_base, memory_order_relaxed) <
                    atomic_load_explicit(&slot->second_length, memory_order_relaxed))) target = env;
                break;
            }
            if (!table || !*table) break;
            slot = &(*table++)->slot;
        }
        atomic_fetch_sub(&fault_scans, 1);
        if (target) {
            errno = saved_errno;
            siglongjmp(*target, 1);
        }
    }

#if defined(__ANDROID__) && defined(__LP64__)
    crash_handler previous = atomic_load(&android_crash_handler);
    if (previous) {
        errno = saved_errno;
        previous(signo, info, context);
        return;
    }
#endif
    // SIGBUS is blocked during delivery. Re-raise with default disposition.
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigset_t bus;
    if (sigemptyset(&action.sa_mask) == 0 && sigaction(signo, &action, nullptr) == 0 &&
        sigemptyset(&bus) == 0 && sigaddset(&bus, signo) == 0 && raise(signo) == 0) {
        pthread_sigmask(SIG_UNBLOCK, &bus, nullptr);
    }
    _exit(128 + signo);
}

#ifdef __ANDROID__
// PluginHost unlinks its temporary .so after loading it. Keep its file identity
// until initialization so Bionic can retain this exact image, even after an unlink.
static int handler_image_fd = -1;

__attribute__((constructor)) static void remember_handler_image(void)
{
    Dl_info image;
    if (dladdr(&caller_slot, &image) && image.dli_fname) {
        handler_image_fd = open(image.dli_fname, O_RDONLY | O_CLOEXEC);
    }
}

__attribute__((destructor)) static void release_handler_image_fd(void)
{
    if (handler_image_fd >= 0) {
        close(handler_image_fd);
        handler_image_fd = -1;
    }
}
#endif

static bool pin_handler_image(void **reference)
{
    Dl_info image;
    if (!dladdr(&caller_slot, &image) || !image.dli_fname) {
        return false;
    }
#if defined(__APPLE__)
    if (((const struct mach_header *)image.dli_fbase)->filetype == MH_EXECUTE) {
        return true;
    }
#else
    Dl_info executable;
    if (dladdr((const void *)getauxval(AT_PHDR), &executable) && executable.dli_fbase == image.dli_fbase) {
        return true;
    }
#endif
    // Keep this loader reference for the lifetime of the process.
#ifdef __ANDROID__
    if (handler_image_fd >= 0) {
        const android_dlextinfo info = {.flags = ANDROID_DLEXT_USE_LIBRARY_FD, .library_fd = handler_image_fd};
        *reference = android_dlopen_ext(image.dli_fname, RTLD_NOW | RTLD_NOLOAD, &info);
        return *reference != nullptr;
    }
#endif
    *reference = dlopen(image.dli_fname, RTLD_NOW | RTLD_NOLOAD);
    return *reference != nullptr;
}

static signal_files signal_lock = {.fd = -1};
static bool pinned, single_instance;

static uint32_t open_guard(const char *path, bool first, metadata *identity, int *out)
{
    int fd = open(path, O_NOFOLLOW | O_CLOEXEC | O_RDWR | (first ? O_CREAT : 0), 0600);
    if (fd < 0) return native_error();
    struct stat st;
    metadata info = {}, named;
    uint32_t error = fstat(fd, &st) ? native_error() : from_stat(&st, &info);
    if (!error) error = inspect_path(path, &named);
    if (!error && (info.size || !same_identity(&info, &named) ||
                   (!first && !same_identity(&info, identity)))) error = EINVAL;
    if (error) { close(fd); return error; }
    *out = fd;
    *identity = info;
    return 0;
}

static uint32_t pin_signal(void)
{
    if (!atomic_is_lock_free(&fault_workers) || !atomic_is_lock_free(&fault_scans)) return ENOTSUP;
    if (!atomic_is_lock_free(&caller_slot.owner)) return ENOTSUP;
    if (!atomic_is_lock_free(&caller_slot.env)) return ENOTSUP;
    if (!atomic_is_lock_free(&caller_slot.base)) return ENOTSUP;
    if (!atomic_is_lock_free(&caller_slot.length)) return ENOTSUP;
    if (!atomic_is_lock_free(&caller_slot.second_base)) return ENOTSUP;
    if (!atomic_is_lock_free(&caller_slot.second_length)) return ENOTSUP;
    if (!pinned) {
        void *reference = nullptr;
        if (!pin_handler_image(&reference)) return ENOTSUP;
        pinned = true;
#ifdef __ANDROID__
        // The loader reference now owns this generation, even after unlink.
        release_handler_image_fd();
#endif
    }
    return 0;
}

static bool reserved_file(const metadata *file)
{
    return signal_lock.id.identified && same_identity(file, &signal_lock.id);
}

static uint32_t stop_signal(void)
{
    int fd = signal_lock.fd;
    free(signal_lock.path);
    signal_lock = (signal_files){.fd = -1};
    single_instance = false;
    return fd != -1 && close(fd) ? native_error() : 0;
}

static uint32_t inspect_parent(const char *path, const char *leaf, struct stat *parent)
{
    char *directory = strndup(path, (size_t)(leaf - path));
    if (!directory) return ENOMEM;
    uint32_t error = stat(directory, parent) ? native_error() : 0;
    free(directory);
    return error;
}

// Compare directory entries even when the leaf is absent.
static uint32_t same_guard_name(const char *guard, const char *other, bool *same)
{
    *same = !strcmp(guard, other);
    if (*same) return 0;
    const char *guard_leaf = strrchr(guard, '/') + 1;
    const char *other_leaf = strrchr(other, '/') + 1;
    if (strcmp(guard_leaf, other_leaf)) return 0;
    struct stat a, b;
    uint32_t error = inspect_parent(guard, guard_leaf, &a);
    if (!error) error = inspect_parent(other, other_leaf, &b);
    if (error == ENOENT || error == ENOTDIR) return 0;
    if (!error) *same = a.st_dev == b.st_dev && a.st_ino == b.st_ino;
    return error;
}

static mapped_file_status prepare_signal(const operation *request, uint32_t *error)
{
    if (!single_instance && !signal_lock.path) return MAPPED_FILE_INVALID_STATE;
    const mapped_file *file = request->object;
    const metadata *source = &file->cached.baseline;
    if (reserved_file(source)) return MAPPED_FILE_INVALID_ARGUMENT;
    if (single_instance) {
        *error = pin_signal();
        return *error ? MAPPED_FILE_GUARD_FAILED : MAPPED_FILE_OK;
    }
    const char *path = signal_lock.path;
    if (!signal_lock.id.identified) {
        // O_CREAT must not recreate a removed source or claim the backup.
        metadata named;
        *error = inspect_path(file->path, &named);
        if (*error == ENOENT || *error == ENOTDIR || (named.identified && !same_identity(source, &named))) {
            *error = 0;
            return MAPPED_FILE_REPLACED;
        }
        if (*error) return native_io_status(*error);
        bool alias;
        *error = same_guard_name(path, file->path, &alias);
        if (*error) return native_io_status(*error);
        if (alias || (!inspect_path(path, &named) && same_identity(source, &named)))
            return MAPPED_FILE_INVALID_ARGUMENT;
        if (request->kind != reading) {
            *error = same_guard_name(path, file->backup, &alias);
            if (alias) *error = EEXIST;
            if (*error) return MAPPED_FILE_BACKUP_FAILED;
        }
        *error = open_guard(path, true, &signal_lock.id, &signal_lock.fd);
        if (*error) return MAPPED_FILE_IO_ERROR;
        if (reserved_file(source)) return MAPPED_FILE_INVALID_ARGUMENT;
    }
    *error = pin_signal();
    return *error ? MAPPED_FILE_GUARD_FAILED : MAPPED_FILE_OK;
}

static uint32_t check_mask(bool setup)
{
    sigset_t mask;
    if (sigemptyset(&mask) || sigaddset(&mask, SIGBUS)) return native_error();
    int rc = setup ? pthread_sigmask(SIG_UNBLOCK, &mask, nullptr) : 0;
    if (!rc) rc = pthread_sigmask(SIG_SETMASK, nullptr, &mask);
    return rc ? (uint32_t)rc : (sigismember(&mask, SIGBUS) ? EINVAL : 0);
}

static uint32_t acquire_signal(operation *op)
{
    if (single_instance) return 0;
    uint32_t error = signal_lock.fd == -1
        ? open_guard(signal_lock.path, false, &signal_lock.id, &signal_lock.fd) : 0;
    if (error) return error;
    while (flock(signal_lock.fd, LOCK_EX))
        if (errno != EINTR) return native_error();
    op->guard.locked = true;
    metadata named;
    error = inspect_path(signal_lock.path, &named);
    if (!error && !same_identity(&signal_lock.id, &named)) error = ESTALE;
    return error;
}

static uint32_t install_handler(operation *op)
{
    if (sigaction(SIGBUS, nullptr, &op->guard.previous)) return native_error();
    struct sigaction action = {.sa_sigaction = dispatch, .sa_flags = SA_SIGINFO};
    if (op->guard.previous.sa_handler == SIG_DFL) {
        if (sigemptyset(&action.sa_mask)) return native_error();
#if defined(__ANDROID__) && defined(__LP64__)
        atomic_store(&android_crash_handler, nullptr);
    } else if (android_system_handler(&op->guard.previous)) {
        action = op->guard.previous;
        action.sa_sigaction = dispatch;
        atomic_store(&android_crash_handler, op->guard.previous.sa_sigaction);
#endif
    } else return ENOTSUP;
    if (sigaction(SIGBUS, &action, nullptr)) return native_error();
    op->guard.installed = true;
    return 0;
}

static uint32_t restore_handler(operation *op)
{
    if (op->guard.installed && sigaction(SIGBUS, &op->guard.previous, nullptr)) {
        poisoned = true; // Keep the lock and pinned code reachable.
        return native_error();
    }
    return 0;
}

static uint32_t release_signal(operation *op)
{
    if (!op->guard.locked) return 0;
    bool injected = TEST_FAIL("unlock", 0, 0);
    if (!injected && !flock(signal_lock.fd, LOCK_UN)) return 0;
    uint32_t error = injected ? EIO : native_error();
    int fd = signal_lock.fd;
    signal_lock.fd = -1;
    if (error == EBADF || close(fd)) poisoned = true;
    return error;
}

static void publish_range(size_t index, const entry *e)
{
    checkpoint_slot *slot = slot_for(index);
    atomic_store(&slot->length, 0);
    atomic_store(&slot->base, e ? (uintptr_t)e->bytes : 0);
    if (e) atomic_store(&slot->length, e->mapped_size);
}
static void publish_second(size_t index, const entry *e)
{
    checkpoint_slot *slot = slot_for(index);
    atomic_store(&slot->second_length, 0);
    atomic_store(&slot->second_base, e ? (uintptr_t)e->bytes : 0);
    if (e) atomic_store(&slot->second_length, e->mapped_size);
}

static uint32_t backup_stat(const struct stat *st, metadata *info)
{
    if (st->st_nlink != 1) return EINVAL;
    return from_stat(st, info);
}

static uint32_t inspect_backup_path(const char *path, metadata *info)
{
    struct stat st;
    return lstat(path, &st) ? native_error() : backup_stat(&st, info);
}

static uint32_t prepare_backup(mapped_file *f)
{
    staging_file *b = &f->staging;
    if (signal_lock.path) {
        bool alias;
        uint32_t error = same_guard_name(signal_lock.path, f->backup, &alias);
        if (error || alias) return error ? error : EEXIST;
    }
    const char *slash = strrchr(f->backup, '/');
    if (!slash || !slash[1]) return EINVAL;
    b->guard.leaf = slash + 1;
    char *dir = strndup(f->backup, (size_t)(b->guard.leaf - f->backup));
    if (!dir) return ENOMEM;
    b->guard.directory = open(dir, O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    free(dir);
    if (b->guard.directory < 0) return native_error();

    struct stat previous;
    if (fstatat(b->guard.directory, b->guard.leaf, &previous, AT_SYMLINK_NOFOLLOW) == 0) {
        uint32_t error = backup_stat(&previous, &b->previous_version);
        if (error || same_identity(&b->previous_version, &f->cached.baseline) || reserved_file(&b->previous_version))
            return error ? error : EEXIST;
        int fd = openat(b->guard.directory, b->guard.leaf, O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_RDWR);
        if (fd < 0) return native_error();
        error = lock_backup(fd);
        struct stat held, named;
        if (!error && (fstat(fd, &held) || fstatat(b->guard.directory, b->guard.leaf, &named, AT_SYMLINK_NOFOLLOW)))
            error = native_error();
        if (!error && (!S_ISREG(named.st_mode) || named.st_nlink != 1 ||
                       named.st_dev != previous.st_dev || named.st_ino != previous.st_ino ||
                       named.st_dev != held.st_dev || named.st_ino != held.st_ino)) error = ESTALE;
        b->previous = fd;
        return error;
    } else if (errno != ENOENT) return native_error();
    return 0;
}

static uint32_t create_backup_native(staging_file *b, const char *path)
{
    const char *leaf = strrchr(path, '/') + 1;
    int fd;
    do {
        fd = openat(b->guard.directory, leaf,
                    O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_RDWR, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return native_error();
    b->view.file = fd;
    struct stat st;
    return fstat(fd, &st) ? native_error() : backup_stat(&st, &b->view.baseline);
}

static bool name_taken(uint32_t error) { return error == EEXIST; }

static uint32_t replace_backup_native(mapped_file *f)
{
    const staging_file *b = &f->staging;
    int dir = b->guard.directory;
    return renameat(dir, strrchr(b->pending, '/') + 1, dir, b->guard.leaf) ? native_error() : 0;
}

static uint32_t discard_pending(const staging_file *b)
{
    const char *leaf = strrchr(b->pending, '/') + 1;
    struct stat held, named;
    if (fstat((int)b->view.file, &held) ||
        fstatat(b->guard.directory, leaf, &named, AT_SYMLINK_NOFOLLOW)) return native_error();
    if (held.st_dev != named.st_dev || held.st_ino != named.st_ino) return ESTALE;
    return unlinkat(b->guard.directory, leaf, 0) ? native_error() : 0;
}

static uint32_t delete_backup_native(const mapped_file *f)
{
    const staging_file *b = &f->staging;
    struct stat st;
    metadata named;
    if (fstatat(b->guard.directory, b->guard.leaf, &st, AT_SYMLINK_NOFOLLOW)) return native_error();
    uint32_t error = backup_stat(&st, &named);
    if (error || !same_identity(&named, &b->view.baseline)) return error ? error : ESTALE;
    if (unlinkat(b->guard.directory, b->guard.leaf, 0)) return native_error();
    return sync_file(b->guard.directory);
}
static uint32_t io_error(void) { return EIO; }
static bool missing_path(uint32_t error) { return error == ENOENT || error == ENOTDIR; }

static uint32_t metadata_of(intptr_t file, metadata *out)
{
    out->identified = false;
    struct stat st;
    if (fstat((int)file, &st)) return native_error();
    return from_stat(&st, out);
}

static void lock(mutex *m) { pthread_mutex_lock(m); }
static void unlock(mutex *m) { pthread_mutex_unlock(m); }
static void wait_for(condition *c, mutex *m) { pthread_cond_wait(c, m); }
static void notify(condition *c) { pthread_cond_signal(c); }

static int disable_cancel(void)
{
    int old = 0;
#ifndef __ANDROID__
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old);
#endif
    return old;
}

static void restore_cancel(int old)
{
#ifdef __ANDROID__
    (void)old;
#else
    pthread_setcancelstate(old, nullptr);
#endif
}

static bool absolute_backup(const char *name) { return *name == '/'; }
static bool valid_backup(const char *name) { (void)name; return true; }
static const char *last_separator(const char *path) { return strrchr(path, '/'); }
static uint32_t resume_read(mapped_file *f) { (void)f; return 0; }
static void destroy_idle(mapped_file *f) { (void)f; }

static uint32_t retire_view(operation *op, bool keep)
{
    entry *e = &op->object->cached;
    uint32_t error = !keep && e->bytes ?
        (TEST_FAIL("source_unmap", 0, e->mapped_size) ? io_error() : unmap_native(e)) : 0;
    if (op->locked) {
        uint32_t rc = TEST_FAIL("source_unlock", 0, 0) ? io_error() : data_lock(e->file, false, op->kind != reading);
        if (rc) { close_native(e->file); e->file = -1; }
        if (!error) error = rc;
    }
    return error;
}

static void init_backup(staging_file *b) { b->guard.directory = -1; }
static uint32_t close_backup_guard(staging_file *b)
{
    return b->guard.directory != -1 ? close_native(b->guard.directory) : 0;
}

static uint32_t sync_backup(const staging_file *b)
{
    return TEST_FAIL("dirsync", 0, 0) ? EIO : sync_file(b->guard.directory);
}

static bool keep_write_view(void) { return true; }
static bool need_source_upgrade(const entry *e, bool write) { return write && !e->writable; }

static uint32_t protect_source_view(entry *e, bool write)
{
    if (!e->bytes || e->view_writable == write) return 0;
    if (mprotect(e->bytes, e->mapped_size, PROT_READ | (write ? PROT_WRITE : 0))) return native_error();
    e->view_writable = write;
    return 0;
}

// The jump abandons only perform() and its callees. Operation state lives
// in the outer caller's frame, and each worker cleans up its own slot.
static void guarded(operation *op, size_t index)
{
    uint32_t error = check_mask(false);
    if (error) {
        lock(&queue);
        op->status = MAPPED_FILE_GUARD_FAILED;
        op->error = error;
        unlock(&queue);
        return;
    }
    checkpoint_slot *slot = slot_for(index);
    sigjmp_buf env;
    if (sigsetjmp(env, 1) == 0) {
        atomic_store(&slot->owner, pthread_self());
        publish_range(index, &op->object->cached);
        if (op->kind != reading) publish_second(index, &op->object->staging.view);
        atomic_store(&slot->env, &env);
        perform(op, index);
    } else report_fault(op);
    atomic_store(&slot->env, nullptr);
    publish_range(index, nullptr);
    if (op->kind != reading) publish_second(index, nullptr);
    atomic_store(&slot->owner, (pthread_t)0);
}

static void *worker_main(void *ptr)
{
    worker *w = ptr;
    uint64_t seen = 0;
    (void)disable_cancel();
    (void)worker_ready(check_mask(true));
    while (claim_work(w, &seen)) {
        operation *op = w->job;
        guarded(op, w->index);
        acknowledge(op);
    }
    return nullptr;
}

static uint32_t start_worker(worker *w)
{
    int rc = pthread_cond_init(&w->wake, nullptr);
    if (!rc) {
        rc = pthread_create(&w->thread, nullptr, worker_main, w);
        if (rc) pthread_cond_destroy(&w->wake);
    }
    return (uint32_t)rc;
}

static uint32_t join_worker(worker *w)
{
    int rc = pthread_join(w->thread, nullptr);
    if (!rc) rc = pthread_cond_destroy(&w->wake);
    return (uint32_t)rc;
}

static void attempt(operation *op, int old)
{
    (void)old;
    execute(op);
    finish(op, false);
}

static uint32_t check_caller(void) { return check_mask(false); }

#endif

// Shared execution and batch planning
static mapped_file_status native_io_status(uint32_t error)
{
    if (!error) return MAPPED_FILE_OK;
    return error == memory_error() ? MAPPED_FILE_OUT_OF_MEMORY : MAPPED_FILE_IO_ERROR;
}

static int enter(void)
{
    int old = disable_cancel();
    lock(&gate);
    inside = true;
    return old;
}

static mapped_file_status leave(int old, mapped_file_status result, uint32_t error)
{
    inside = false;
    unlock(&gate);
    restore_cancel(old);
    if (error) restore_error(error);
    return result;
}

static void clear_arena(batch_arena *arena)
{
    if (arena) arena->used = arena->count = 0;
}

// Keep the jobs intact through retries. Return the empty arena only after
// the last worker has finished and before restoring cancellation.
static void release_batch(const operation *op)
{
    if (op->return_arena) {
        clear_arena(op->batch);
        *op->return_arena = op->batch;
    } else {
        free(op->batch);
    }
}

static mapped_file_status leave_execution(const operation *op, int old,
                                          mapped_file_status result, uint32_t error)
{
    release_batch(op);
    return leave(old, result, error);
}

static mapped_file_status no_memory(void)
{
    restore_error(memory_error());
    return MAPPED_FILE_OUT_OF_MEMORY;
}

#ifndef _WIN32
mapped_file_status mapped_file_executor_set_lock_path(const char *path)
{
    if (inside) return MAPPED_FILE_NESTED;
    if (!path || path[0] != '/' || !path[1]) return MAPPED_FILE_INVALID_ARGUMENT;
    int old = enter();
    if (poisoned || single_instance) return leave(old, MAPPED_FILE_INVALID_STATE, 0);
    if (signal_lock.path) {
        mapped_file_status status = strcmp(signal_lock.path, path)
            ? MAPPED_FILE_INVALID_STATE : MAPPED_FILE_OK;
        return leave(old, status, 0);
    }
    signal_lock.path = strdup(path);
    return signal_lock.path ? leave(old, MAPPED_FILE_OK, 0)
                            : leave(old, MAPPED_FILE_OUT_OF_MEMORY, memory_error());
}

mapped_file_status mapped_file_executor_set_single_instance(void)
{
    if (inside) return MAPPED_FILE_NESTED;
    int old = enter();
    if (poisoned || signal_lock.path) return leave(old, MAPPED_FILE_INVALID_STATE, 0);
    single_instance = true;
    return leave(old, MAPPED_FILE_OK, 0);
}
#endif

size_t mapped_read_batch_size(const mapped_read_batch *batch)
{
    return batch && batch->private_arena ? batch->private_arena->count : 0;
}

size_t mapped_edit_batch_size(const mapped_edit_batch *batch)
{
    return batch && batch->private_arena ? batch->private_arena->count : 0;
}

void mapped_read_batch_clear(mapped_read_batch *batch)
{
    if (!batch) return;
    clear_arena(batch->private_arena);
    batch->private_status = MAPPED_FILE_OK;
}

void mapped_edit_batch_clear(mapped_edit_batch *batch)
{
    if (!batch) return;
    clear_arena(batch->private_arena);
    batch->private_status = MAPPED_FILE_OK;
}

void mapped_read_batch_free(mapped_read_batch *batch)
{
    if (!batch) return;
    free(batch->private_arena);
    *batch = (mapped_read_batch){0};
}

void mapped_edit_batch_free(mapped_edit_batch *batch)
{
    if (!batch) return;
    free(batch->private_arena);
    *batch = (mapped_edit_batch){0};
}

// Keep reallocation out of the per-job loop, even with link-time inlining.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static mapped_file_status grow_arena(batch_arena **storage, size_t record_size,
                                     size_t extra, size_t maximum, bool exact)
{
    batch_arena *arena = *storage;
    size_t count = arena ? arena->count : 0;
    size_t used = arena ? arena->used : 0;
    size_t capacity = arena ? arena->capacity : 0;
    size_t occupied = sizeof *arena + count * record_size + used;
    if (extra > maximum - occupied) return MAPPED_FILE_INVALID_ARGUMENT;
    size_t required = occupied + extra;
    if (required <= capacity) return MAPPED_FILE_OK;
    // Round the allocation once. Argument and payload bytes are packed.
    // The maximum is already rounded down to a multiple of batch_alignment.
    size_t next = exact ? (required + batch_alignment - 1) / batch_alignment * batch_alignment
                        : (capacity ? capacity : initial_batch_capacity);
    while (next < required)
        next = next > maximum / batch_growth_factor ? maximum : next * batch_growth_factor;
    if (TEST_FAIL("batch_alloc", count, next)) return no_memory();
    arena = realloc(arena, next);
    if (!arena) return no_memory();
    uint8_t *base = (void *)arena;
    if (used) memmove(base + next - used, base + capacity - used, used);
    *arena = (batch_arena){.capacity = next, .used = used, .count = count};
    *storage = arena;
    return MAPPED_FILE_OK;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
static inline mapped_file_status reserve_record(batch_arena **storage, size_t record_size,
                                                size_t length)
{
    const size_t maximum = (size_t)PTRDIFF_MAX / batch_alignment * batch_alignment;
    if (length > maximum) return MAPPED_FILE_INVALID_ARGUMENT;
    size_t extra = record_size + length;
    batch_arena *arena = *storage;
    // Successful appends keep the header, records and tail within capacity.
    if (!arena || extra > arena->capacity - sizeof *arena - arena->count * record_size - arena->used)
        return grow_arena(storage, record_size, extra, maximum, false);
    return MAPPED_FILE_OK;
}

static inline size_t store_bytes(batch_arena *arena, const void *bytes, size_t length)
{
    if (!length) return 0;
    size_t from_end = arena->used + length;
    arena->used = from_end;
    memcpy((uint8_t *)arena + (arena->capacity - from_end), bytes, length);
    return from_end;
}

mapped_file_status mapped_read_batch_reserve(mapped_read_batch *batch,
    size_t jobs, size_t arg_bytes)
{
    if (!batch) return MAPPED_FILE_INVALID_ARGUMENT;
    if (batch->private_status) return batch->private_status;
    if (inside) return batch->private_status = MAPPED_FILE_NESTED;
    if (!jobs && !arg_bytes) return MAPPED_FILE_OK;
    const size_t maximum = (size_t)PTRDIFF_MAX / batch_alignment * batch_alignment;
    if (arg_bytes > maximum || jobs > (maximum - arg_bytes) / sizeof(read_job))
        return batch->private_status = MAPPED_FILE_INVALID_ARGUMENT;
    return batch->private_status = grow_arena(&batch->private_arena, sizeof(read_job),
        jobs * sizeof(read_job) + arg_bytes, maximum, true);
}

// Clang can inline the public entry points across translation units with
// LTO. Keep ordinary external definitions for separate compilation.
#if defined(__clang__) && defined(__OPTIMIZE__)
#define MFIO_SUBMIT __attribute__((always_inline))
#else
#define MFIO_SUBMIT
#endif
MFIO_SUBMIT mapped_file_status mapped_read_batch_add_raw(mapped_read_batch *batch,
    mapped_read_callback invoke, const void *args, size_t arg_bytes)
{
    if (!batch) return MAPPED_FILE_INVALID_ARGUMENT;
    if (batch->private_status) return batch->private_status;
    if (inside) return batch->private_status = MAPPED_FILE_NESTED;
    if (!invoke || (arg_bytes != 0) != (args != nullptr))
        return batch->private_status = MAPPED_FILE_INVALID_ARGUMENT;
    mapped_file_status status = reserve_record(&batch->private_arena, sizeof(read_job), arg_bytes);
    if (status) return batch->private_status = status;
    batch_arena *arena = batch->private_arena;
    size_t from_end = store_bytes(arena, args, arg_bytes);
    read_job *jobs = (void *)(arena + 1);
    jobs[arena->count++] = (read_job){invoke, from_end};
    return MAPPED_FILE_OK;
}

static inline mapped_file_status append(mapped_edit_batch *batch, enum edit_kind kind,
                                        uint64_t at, const void *source, size_t count)
{
    if (!batch) return MAPPED_FILE_INVALID_ARGUMENT;
    if (batch->private_status) return batch->private_status;
    if (inside) return batch->private_status = MAPPED_FILE_NESTED;
    if (!count) return MAPPED_FILE_OK;
    if (at > PTRDIFF_MAX || count > PTRDIFF_MAX || (!source && kind != erase))
        return batch->private_status = MAPPED_FILE_INVALID_ARGUMENT;
    size_t length = source ? count : 0;
    mapped_file_status status = reserve_record(&batch->private_arena, sizeof(edit_record), length);
    if (status) return batch->private_status = status;
    batch_arena *arena = batch->private_arena;
    size_t index = arena->count;
    size_t from_end = store_bytes(arena, source, length);
    edit_record *items = (void *)(arena + 1);
    items[index] = (edit_record){kind, (size_t)at, count, from_end};
    arena->count = index + 1;
    return MAPPED_FILE_OK;
}

mapped_file_status mapped_edit_batch_reserve(mapped_edit_batch *batch,
    size_t edits, size_t payload_bytes)
{
    if (!batch) return MAPPED_FILE_INVALID_ARGUMENT;
    if (batch->private_status) return batch->private_status;
    if (inside) return batch->private_status = MAPPED_FILE_NESTED;
    if (!edits && !payload_bytes) return MAPPED_FILE_OK;
    const size_t maximum = (size_t)PTRDIFF_MAX / batch_alignment * batch_alignment;
    if (payload_bytes > maximum || edits > (maximum - payload_bytes) / sizeof(edit_record))
        return batch->private_status = MAPPED_FILE_INVALID_ARGUMENT;
    return batch->private_status = grow_arena(&batch->private_arena, sizeof(edit_record),
        edits * sizeof(edit_record) + payload_bytes, maximum, true);
}

MFIO_SUBMIT mapped_file_status mapped_edit_batch_add_overwrite(mapped_edit_batch *batch,
    uint64_t offset, const void *source, size_t count)
{
    return append(batch, overwrite, offset, source, count);
}

MFIO_SUBMIT mapped_file_status mapped_edit_batch_add_insert(mapped_edit_batch *batch,
    uint64_t offset, const void *source, size_t count)
{
    return append(batch, insert, offset, source, count);
}

MFIO_SUBMIT mapped_file_status mapped_edit_batch_add_erase(mapped_edit_batch *batch,
    uint64_t offset, size_t count)
{
    return append(batch, erase, offset, nullptr, count);
}
#undef MFIO_SUBMIT

static bool different_identity(const metadata *m, const metadata *baseline)
{
    return m->identified && !same_identity(m, baseline);
}

// Establish identity independently of the accepted metadata. Reads can
// start from a new version of the same object, while a write must match
// the file version on which its original offsets were based.
static mapped_file_status inspect_current(const mapped_file *f, const entry *e,
                                          metadata *actual, uint32_t *error)
{
    metadata named;
    uint32_t handle_error = metadata_of(e->file, actual);
    uint32_t path_error = inspect_path(f->path, &named);
    if (missing_path(path_error) || different_identity(&named, &e->baseline) ||
        different_identity(actual, &e->baseline)) {
        *error = 0;
        return MAPPED_FILE_REPLACED;
    }
    *error = handle_error ? handle_error : path_error;
    if (*error) return native_io_status(*error);
    if (!named.identified || !actual->identified) {
        *error = io_error();
        return MAPPED_FILE_IO_ERROR;
    }
    if (named.size != actual->size || !same_time(&named, actual)) return MAPPED_FILE_CHANGED;
    return MAPPED_FILE_OK;
}

static mapped_file_status check_scope(operation *op, metadata *actual, uint32_t *error)
{
    mapped_file *f = op->object;
    mapped_file_status s = inspect_current(f, &f->cached, actual, error);
    if (s) return s;
    return actual->size == op->expected_size && (op->publication != untouched || same_time(actual, &op->initial))
        ? MAPPED_FILE_OK : MAPPED_FILE_CHANGED;
}

static uint32_t discard_view(mapped_file *f)
{
    uint32_t error = resume_read(f);
    uint32_t rc = unmap_native(&f->cached);
    if (rc) f->state = refresh_required;
    return error ? error : rc;
}

static void init_staging(staging_file *b)
{
    *b = (staging_file){.view = {.file = -1, .writable = true}, .previous = -1};
    init_backup(b);
}

// Relinquish a promoted backup without ever deleting the new source.
static uint32_t detach_stage(staging_file *b)
{
    uint32_t error = unmap_native(&b->view);
    if (error) return error;
    if (b->view.file != -1) error = close_native(b->view.file);
    uint32_t guard_error = close_backup_guard(b);
    init_staging(b);
    return error ? error : guard_error;
}

static mapped_file_status check_refresh_alias(const mapped_file *f, const metadata *source, uint32_t *error)
{
    const metadata *backup = &f->staging.view.baseline;
    if (!backup->identified || !same_identity(source, backup)) return MAPPED_FILE_OK;
    metadata named;
    *error = inspect_path(f->backup, &named);
    if (missing_path(*error)) {
        // Forward recovery can move the backup to the source name.
        *error = 0;
        return MAPPED_FILE_OK;
    }
    if (*error) return native_io_status(*error);
    return same_identity(source, &named) ? MAPPED_FILE_INVALID_ARGUMENT : MAPPED_FILE_OK;
}

#ifndef _WIN32
static access_snapshot validated_access(metadata seen, enum access_mode mode)
{
    return (access_snapshot){seen, geteuid(), getegid(), mode};
}

static bool same_permissions(const metadata *a, const metadata *b)
{
    return same_identity(a, b) && a->mode == b->mode && a->owner == b->owner && a->group == b->group;
}

// A retained writable descriptor alone cannot establish current write access.
// Only an O_RDWR open covers both modes. A later O_RDONLY probe replaces it.
static bool reuse_access(const mapped_file *f, bool write)
{
    const access_snapshot *v = &f->validation;
    if (v->mode == attributes || (write && v->mode != writable) ||
        v->user != geteuid() || v->group != getegid()) return false;
    metadata named = {0};
    if (inspect_path(f->path, &named) || reserved_file(&named)) return false;
    return same_permissions(&v->seen, &named) && same_version(&v->seen, &named) &&
           v->seen.changed_at.tv_sec == named.changed_at.tv_sec &&
           v->seen.changed_at.tv_nsec == named.changed_at.tv_nsec;
}
#endif

static mapped_file_status refresh_locked(mapped_file *f, uint32_t *error)
{
#ifndef _WIN32
    f->validation.mode = attributes;
#endif
    *error = discard_view(f);
    if (*error) return MAPPED_FILE_IO_ERROR;
    entry candidate = {.file = -1};
    *error = open_native(f->path, readable, &candidate.file, &candidate.baseline);
    if (*error) return native_io_status(*error);
#ifndef _WIN32
    // Capture what the open observed, before waiting for the data lock.
    access_snapshot opened = validated_access(candidate.baseline, readable);
#endif
    if (reserved_file(&candidate.baseline)) {
        close_native(candidate.file);
        return MAPPED_FILE_INVALID_ARGUMENT;
    }
    *error = data_lock(candidate.file, true, false);
    mapped_file_status s = MAPPED_FILE_IO_ERROR;
    if (!*error) {
        *error = metadata_of(candidate.file, &candidate.baseline);
        if (!*error) {
            metadata actual = {0};
            s = inspect_current(f, &candidate, &actual, error);
            if (!s) s = check_refresh_alias(f, &actual, error);
            if (!s) candidate.baseline = actual;
        }
        uint32_t rc = data_lock(candidate.file, false, false);
        if (rc && !s) { *error = rc; s = MAPPED_FILE_IO_ERROR; }
    }
    if (!s && f->staging.valid && !f->staging.failed &&
        same_identity(&candidate.baseline, &f->staging.view.baseline)) {
        *error = detach_stage(&f->staging);
        if (*error) s = MAPPED_FILE_BACKUP_CLEANUP_FAILED;
    }
    if (s) close_native(candidate.file);
    else {
        if (f->cached.file != -1) close_native(f->cached.file);
        f->cached = candidate;
#ifndef _WIN32
        f->validation = opened;
#endif
        // A same-size external overwrite may share the previous timestamp.
        f->rebuild_stage = true;
        f->write_version = candidate.baseline;
        f->write_stale = false;
        f->state = current_file;
    }
    return s;
}

mapped_file_status mapped_file_refresh(mapped_file *f)
{
    if (inside) return MAPPED_FILE_NESTED;
    if (!f) return MAPPED_FILE_INVALID_ARGUMENT;
    int old = enter();
    uint32_t error = 0;
    mapped_file_status s = poisoned ? MAPPED_FILE_INVALID_STATE : refresh_locked(f, &error);
    return leave(old, s, error);
}

static uint32_t check_backup(const mapped_file *f, size_t size, bool check_version, metadata *actual)
{
    const entry *b = &f->staging.view;
    metadata named;
    uint32_t error = metadata_of(b->file, actual);
    if (!error) error = inspect_backup_path(f->staging.pending ? f->staging.pending : f->backup, &named);
    if (error) return error;
    if (!same_identity(actual, &b->baseline) || !same_version(actual, &named) ||
        actual->size != size || (check_version && !same_version(actual, &b->baseline)))
        return io_error();
    return 0;
}

static uint32_t close_source(mapped_file *f)
{
    uint32_t error = discard_view(f);
    destroy_idle(f);
    if (f->cached.file != -1) {
        uint32_t rc = close_native(f->cached.file);
        if (!error) error = rc;
    }
    return error;
}

mapped_file_status mapped_file_close(mapped_file *f, bool delete_backup)
{
    if (inside) return MAPPED_FILE_NESTED;
    if (!f) return MAPPED_FILE_OK;
    int old = enter();
    uint32_t source_error = close_source(f);
    staging_file *b = &f->staging;
    uint32_t backup_error = b->deferred_cleanup_error;
    uint32_t unmap_error = unmap_native(&b->view);
    if (!backup_error) backup_error = unmap_error;
    if (b->view.file != -1) {
        if (delete_backup && !source_error && !backup_error && b->valid && !b->failed) {
            backup_error = lock_backup(b->view.file);
            metadata actual = {0};
            if (!backup_error) backup_error = check_backup(f, b->view.baseline.size, true, &actual);
            if (!backup_error) {
                metadata source;
                backup_error = inspect_path(f->path, &source);
                // Reads and refresh can accept a changed source. Only a
                // confirmed write synchronizes the backup with that version.
                if (!backup_error && (f->write_stale || f->rebuild_stage ||
                    same_identity(&source, &actual) ||
                    !same_version(&source, &f->synchronized_source))) backup_error = io_error();
            }
            if (!backup_error) backup_error = TEST_FAIL("cleanup", 0, 0) ? io_error() : delete_backup_native(f);
        }
        uint32_t rc = close_native(b->view.file);
        if (!backup_error) backup_error = rc;
    }
    uint32_t rc = close_backup_guard(b);
    if (!backup_error) backup_error = rc;
    free(f->plan_scratch);
    free(f->path);
    free(f->backup);
    free(f);
    return leave(old, backup_error ? MAPPED_FILE_BACKUP_CLEANUP_FAILED : native_io_status(source_error),
                 backup_error ? backup_error : source_error);
}

static mapped_file_status backup_name(mapped_file *f, const char *name, uint32_t *error)
{
    if (!name) return MAPPED_FILE_OK;
    if (!*name || !valid_backup(name)) return MAPPED_FILE_INVALID_ARGUMENT;
    const char *separator = last_separator(f->path);
    size_t prefix = !absolute_backup(name) && separator ? (size_t)(separator - f->path + 1) : 0;
    size_t size = strlen(name) + 1;
    if (prefix > SIZE_MAX - size) return MAPPED_FILE_INVALID_ARGUMENT;
    char *joined = malloc(prefix + size);
    if (!joined) { *error = memory_error(); return MAPPED_FILE_OUT_OF_MEMORY; }
    memcpy(joined, f->path, prefix);
    memcpy(joined + prefix, name, size);
    *error = path_key(joined, &f->backup);
    free(joined);
    return native_io_status(*error);
}

mapped_file_status mapped_file_open(mapped_file **out, const char *path, const char *backup)
{
    if (!out) return MAPPED_FILE_INVALID_ARGUMENT;
    *out = nullptr;
    if (!path || !*path) return MAPPED_FILE_INVALID_ARGUMENT;
    if (inside) return MAPPED_FILE_NESTED;
    int old = enter();
    if (poisoned) return leave(old, MAPPED_FILE_INVALID_STATE, 0);
    mapped_file *f = calloc(1, sizeof *f);
    if (!f) return leave(old, MAPPED_FILE_OUT_OF_MEMORY, memory_error());
    f->cached.file = -1;
    init_staging(&f->staging);
    uint32_t error = path_key(path, &f->path);
    mapped_file_status s = native_io_status(error);
    if (!s) s = backup_name(f, backup, &error);
    if (!s) s = refresh_locked(f, &error);
    if (s) {
        (void)close_source(f);
        free(f->path);
        free(f->backup);
        free(f);
    } else *out = f;
    return leave(old, s, error);
}


typedef struct {
    size_t begin, end;
} flush_range;

static size_t flush_page_size(void)
{
    static size_t page;
    if (!page) page = native_page_size();
    return page;
}

static flush_range page_range(size_t begin, size_t end, size_t size, size_t page)
{
    begin = page ? begin - begin % page : 0;
    if (page && end % page) {
        size_t padding = page - end % page;
        end += padding < size - end ? padding : size - end;
    }
    return (flush_range){begin, end};
}

static uint32_t flush_pages(const entry *e, flush_range range)
{
    size_t length = range.end - range.begin;
    if (TEST_FAIL("flush", range.begin, length)) return io_error();
    return flush_view_native(e->bytes + range.begin, length);
}

static uint32_t flush_publication(const entry *e, size_t begin, size_t end)
{
    if (begin == end) return 0;
    return flush_pages(e, page_range(begin, end, e->mapped_size, flush_page_size()));
}

// Original indices are submission order. The newest active overwrite wins.
static void push_overwrite(size_t *heap, size_t count, size_t index)
{
    size_t i = count;
    while (i && heap[(i - 1) / 2] < index) {
        heap[i] = heap[(i - 1) / 2];
        i = (i - 1) / 2;
    }
    heap[i] = index;
}

static void pop_overwrite(size_t *heap, size_t remaining)
{
    size_t last = heap[remaining];
    size_t i = 0;
    while (i < remaining / 2) {
        size_t child = 2 * i + 1;
        if (child + 1 < remaining && heap[child + 1] > heap[child]) ++child;
        if (last >= heap[child]) break;
        heap[i] = heap[child];
        i = child;
    }
    heap[i] = last;
}

static bool append_piece(write_plan *plan, size_t source, const uint8_t *payload, size_t count)
{
    if (count > (size_t)PTRDIFF_MAX - plan->size) return false;
    if (payload || source != plan->size)
        plan->pieces[plan->count++] = (write_piece){source, plan->size, count, payload};
    plan->size += count;
    return true;
}

// Both sorts preserve submission order at equal offsets. The other index
// buffer is available for the overwrite heap once sorting finishes.
static const size_t *ordered_indices(const edit_record *items, size_t count,
                                     size_t original, size_t *order)
{
    if (count < minimum_sort_edits) {
        for (size_t i = 0; i < count; ++i) {
            size_t j = i;
            while (j && items[order[j - 1]].at > items[i].at) {
                order[j] = order[j - 1];
                --j;
            }
            order[j] = i;
        }
        return order;
    }
    size_t *out = order + count;
    for (size_t i = 0; i < count; ++i) order[i] = i;
    for (unsigned shift = 0; original; shift += 8, original >>= 8) {
        size_t buckets[256] = {0};
        for (size_t i = 0; i < count; ++i) ++buckets[(items[i].at >> shift) & 255];
        size_t base = 0;
        for (size_t i = 0; i < 256; ++i) {
            size_t n = buckets[i];
            buckets[i] = base;
            base += n;
        }
        for (size_t i = 0; i < count; ++i) {
            size_t index = order[i];
            out[buckets[(items[index].at >> shift) & 255]++] = index;
        }
        size_t *swap = order;
        order = out;
        out = swap;
    }
    return order;
}

static mapped_file_status plan_edits(mapped_file *file, const batch_arena *batch,
                                     write_plan *plan, size_t original)
{
    const size_t count = batch->count;
    const edit_record *items = (const void *)(batch + 1);
    bool sorted = true, linear = true, overwrites_only = true;
    size_t cursor = 0;
    for (size_t i = 0; i < count; ++i) {
        const edit_record *item = &items[i];
        if (item->at > original || (item->kind != insert && item->count > original - item->at))
            return MAPPED_FILE_INVALID_ARGUMENT;
        if (i && item->at < items[i - 1].at) sorted = false;
        if (item->at < cursor) linear = false;
        if (item->kind != overwrite) overwrites_only = false;
        cursor = item->at + (item->kind == insert ? 0 : item->count);
    }

    // Ordered disjoint overwrites need only their output pieces. A size
    // change can also move one original span per edit plus the final tail.
    // General plans allow three pieces per edit and two index arrays.
    size_t index_bytes = linear ? 0 : 2 * sizeof(size_t);
    size_t pieces_per_edit = linear ? (overwrites_only ? 1 : 2) : 3;
    size_t per_edit = index_bytes + pieces_per_edit * sizeof(write_piece);
    size_t tail = linear && overwrites_only ? 0 : sizeof(write_piece);
    if (count > ((size_t)PTRDIFF_MAX - tail) / per_edit) return MAPPED_FILE_INVALID_ARGUMENT;
    size_t bytes = count * per_edit + tail;
    if (TEST_FAIL("plan_alloc", count, bytes)) return no_memory();
    // Retain ordinary plans for this file only. Release exceptional sizes at finish.
    size_t *scratch;
    if (bytes <= maximum_retained_plan_bytes) {
        if (bytes > file->plan_capacity) {
            void *space = realloc(file->plan_scratch, bytes);
            if (!space) return no_memory();
            file->plan_scratch = space;
            file->plan_capacity = bytes;
        }
        scratch = file->plan_scratch;
    } else {
        plan->allocation = malloc(bytes);
        scratch = plan->allocation;
    }
    if (!scratch) return no_memory();
    plan->pieces = (void *)((uint8_t *)scratch + count * index_bytes);
    const size_t *order = sorted ? nullptr : ordered_indices(items, count, original, scratch);
    // Sorted conflicts are known already. Out-of-order edits may become
    // disjoint after sorting, so try the linear path once in that order.
    if (linear || order) {
        // Keep the output cursors local until the entire plan fits. Only
        // reordered edits can still reveal an overlap during this pass.
        write_plan output = {.pieces = plan->pieces};
        cursor = 0;
        size_t i = 0;
        for (; i < count; ++i) {
            const edit_record *item = &items[order ? order[i] : i];
            if (order && item->at < cursor) break;
            if (cursor < item->at && !append_piece(&output, cursor, nullptr, item->at - cursor))
                return MAPPED_FILE_INVALID_ARGUMENT;
            if (item->kind != erase && !append_piece(&output, item->at,
                    batch_bytes(batch, item->payload_from_end), item->count))
                return MAPPED_FILE_INVALID_ARGUMENT;
            cursor = item->at + (item->kind == insert ? 0 : item->count);
        }
        if (i == count) {
            if (cursor < original && !append_piece(&output, cursor, nullptr, original - cursor))
                return MAPPED_FILE_INVALID_ARGUMENT;
            plan->size = output.size;
            plan->count = output.count;
            return MAPPED_FILE_OK;
        }
    }
    // A late conflict discards only the partial output, never the order.
    size_t *heap = order == scratch ? scratch + count : scratch;
    size_t at = 0, next = 0, erased_until = 0, used = 0;
    bool fits = true;
    for (;;) {
        while (next < count) {
            size_t index = order ? order[next] : next;
            const edit_record *edit = &items[index];
            if (edit->at != at) break;
            ++next;
            switch (edit->kind) {
            case insert:
                fits = append_piece(plan, 0, batch_bytes(batch, edit->payload_from_end), edit->count);
                break;
            case erase:
                if (at + edit->count > erased_until) erased_until = at + edit->count;
                break;
            case overwrite: push_overwrite(heap, used++, index); break;
            }
            if (!fits) break;
        }
        if (!fits || at == original) break;
        while (used && items[heap[0]].at + items[heap[0]].count <= at) pop_overwrite(heap, --used);
        size_t end = next < count ? items[order ? order[next] : next].at : original;
        if (at < erased_until) {
            if (end > erased_until) end = erased_until;
        } else {
            const uint8_t *payload = nullptr;
            if (used) {
                const edit_record *edit = &items[heap[0]];
                if (end > edit->at + edit->count) end = edit->at + edit->count;
                payload = batch_bytes(batch, edit->payload_from_end);
                payload += at - edit->at;
            }
            fits = append_piece(plan, at, payload, end - at);
            if (!fits) break;
        }
        at = end;
    }
    return fits ? MAPPED_FILE_OK : MAPPED_FILE_INVALID_ARGUMENT;
}

static mapped_file_status preflight(operation *op)
{
    size_t size = op->expected_size;
    if (op->kind == reading) return MAPPED_FILE_OK;
    if (op->kind == patching) {
        if (op->offset > size || op->count > size - op->offset) return MAPPED_FILE_INVALID_ARGUMENT;
        bool fits = false;
        for (unsigned width = 4; width <= 8; width *= 2) {
            size_t within = op->offset % width;
            if (width > size - (op->offset - within) || op->count > width - within) continue;
            fits = true;
            if (!atomic_supported(width)) continue;
            op->width = width;
            return MAPPED_FILE_OK;
        }
        return fits ? MAPPED_FILE_UNSUPPORTED : MAPPED_FILE_INVALID_ARGUMENT;
    }
    return plan_edits(op->object, op->batch, &op->plan, size);
}

static uint32_t resize_view(operation *op, entry *e, size_t length, bool remap)
{
    bool source = e == &op->object->cached;
    if (source) publish_range(0, nullptr);
    else publish_second(0, nullptr);
    uint32_t error = unmap_native(e);
    if (error) {
        if (source) op->object->state = refresh_required;
        return error;
    }
    if (source && TEST_FAIL("before_resize", 0, length)) return io_error();
    if (!source && TEST_FAIL("backup_resize", 0, length)) return io_error();
#ifdef _WIN32
    if (source) op->publication = uncertain;
#endif
    error = resize_native(e, length);
    if (error) return error;
    if (source) {
        op->expected_size = length;
        op->publication = remap ? incomplete : published;
        if (TEST_FAIL("after_resize", 0, length)) return io_error();
    }
    if (!source) (void)TEST_FAIL("backup_resized", 0, length);
    if (!remap) return 0;
    error = map_native(e, length);
    if (!error) {
        if (source) publish_range(0, e);
        else publish_second(0, e);
    }
    return error;
}

static void store_patch(operation *op, const uint8_t *word, bool into_backup)
{
    entry *e = into_backup ? &op->object->staging.view : &op->object->cached;
    if (!into_backup) op->publication = uncertain;
    (void)TEST_FAIL(into_backup ? "backup_atomic_store" : "atomic_store", op->begin, op->width);
    atomic_native(e, op->begin, op->width, word);
    if (!into_backup) op->publication = published;
}

static void dispatch_workers(operation *op, size_t n);
static uint32_t grow_pool(size_t wanted);

// Partition the sorted, non-overlapping output by bytes. Skip small or
// dense plans unless there is a large transfer to divide among workers.
static uint32_t prepare_copies(operation *op)
{
    const write_plan *plan = &op->plan;
    if (write_workers == 1 || !plan->count) return 0;
    const write_piece *pieces = plan->pieces;
    const write_piece *last = pieces + plan->count - 1;
    size_t end = last->dest + last->count;
    if (plan->count < minimum_sparse_write_pieces && end - pieces->dest < minimum_parallel_write_bytes)
        return 0;
    size_t page = flush_page_size();
    if (!page || (end - 1) / page - pieces->dest / page < minimum_parallel_write_pages - 1) return 0;
    size_t bytes = 0, pages = 0, previous = SIZE_MAX;
    for (size_t i = 0; i < plan->count; ++i) {
        const write_piece *p = pieces + i;
        bytes += p->count;
        size_t first = p->dest / page;
        pages += first != previous;
        previous = (p->dest + p->count - 1) / page;
        pages += previous - first;
    }
    if (bytes < minimum_parallel_write_bytes &&
        (plan->count < minimum_sparse_write_pieces || pages < minimum_parallel_write_pages ||
         bytes / pages >= page / sparse_page_divisor))
        return 0;
    // Serial fallback is safe only if the expansion rolled back cleanly.
    uint32_t error = grow_pool(write_workers - 1);
    if (error) return poisoned ? error : 0;
    op->thread_count = write_workers;
    op->cuts[0] = pieces->dest;
    op->cuts[write_workers] = end;
    size_t i = 0, before = 0;
    for (size_t part = 1; part < write_workers; ++part) {
        size_t target = bytes / write_workers * part;
        while (before + pieces[i].count <= target) before += pieces[i++].count;
        op->first_piece[part] = i;
        op->cuts[part] = pieces[i].dest + (target - before);
    }
    return 0;
}

static void copy_partition(operation *op, size_t index)
{
    uint8_t *source = op->object->cached.bytes;
    uint8_t *backup = op->object->staging.view.bytes;
    size_t low = op->cuts[index], high = op->cuts[index + 1];
    for (size_t i = op->first_piece[index]; i < op->plan.count; ++i) {
        const write_piece *p = op->plan.pieces + i;
        if (p->dest >= high) break;
        size_t start = low > p->dest ? low : p->dest;
        size_t end = p->dest + p->count;
        if (end > high) end = high;
        if (op->into_backup) {
            const uint8_t *from = p->payload ? p->payload : source + p->source;
            memcpy(backup + start, from + (start - p->dest), end - start);
        } else {
            memcpy(source + start, backup + start, end - start);
        }
    }
}

static void parallel_copy(operation *op, bool backup)
{
    op->copying = true;
    op->into_backup = backup;
    dispatch_workers(op, op->thread_count);
    // Already inside the caller's fault guard. If this copy faults, finish()
    // joins outstanding participants before inspecting or retiring any view.
    copy_partition(op, 0);
    lock(&queue);
    while (op->pending) wait_for(&changed, &queue);
    unlock(&queue);
    op->copying = false;
}

static void build_image(operation *op, const uint8_t *word, bool rebuild, size_t size)
{
    const uint8_t *source = op->object->cached.bytes;
    uint8_t *backup = op->object->staging.view.bytes;
    if (op->kind == patching) {
        if (rebuild && op->begin) memcpy(backup, source, op->begin);
        store_patch(op, word, true);
        if (rebuild && op->end < size) memcpy(backup + op->end, source + op->end, size - op->end);
        return;
    }
    size_t at = 0;
    for (size_t i = 0; i < op->plan.count; ++i) {
        const write_piece *p = &op->plan.pieces[i];
        if (rebuild && at < p->dest) memcpy(backup + at, source + at, p->dest - at);
        if (!p->payload) (void)TEST_FAIL("move", p->source, p->count);
        memcpy(backup + p->dest, p->payload ? p->payload : source + p->source, p->count);
        at = p->dest + p->count;
        (void)TEST_FAIL("backup_piece", p->dest, p->count);
    }
    if (rebuild && at < size) memcpy(backup + at, source + at, size - at);
}

// An existing recovery image stays at its name until the new sibling is
// complete. Exclusive creation handles collisions with leftover siblings
// from interrupted writes, including those from another library copy.
static uint32_t create_backup(mapped_file *f)
{
    staging_file *b = &f->staging;
    uint32_t error = 0;
    if (b->previous == -1) {
        error = prepare_backup(f);
        if (error) return error;
    }
    if (b->previous == -1) return create_backup_native(b, f->backup);

    static unsigned sequence; // Serialized by the executor gate.
#ifdef _WIN32
    unsigned pid = (unsigned)GetCurrentProcessId();
#else
    unsigned pid = (unsigned)getpid();
#endif
    const char *sep = last_separator(f->backup);
    size_t prefix = sep ? (size_t)(sep + 1 - f->backup) : 0;
    enum { room = 40 };
    b->pending = malloc(prefix + room);
    if (!b->pending) return memory_error();
    memcpy(b->pending, f->backup, prefix);
    for (unsigned i = 0; i < 128; ++i) {
        snprintf(b->pending + prefix, room, ".mfio-%08x-%08x.tmp", pid, ++sequence);
        error = create_backup_native(b, b->pending);
        if (b->view.file != -1 || !name_taken(error)) break;
    }
    return error;
}

static uint32_t end_replacement(staging_file *b, bool installed)
{
    uint32_t error = 0;
    if (!installed && b->pending && b->view.file != -1)
        error = TEST_FAIL("discard_pending", 0, 0) ? io_error() : discard_pending(b);
    if (b->previous != -1) {
        uint32_t rc = close_native(b->previous);
        if (!error) error = rc;
        b->previous = -1;
    }
    free(b->pending);
    b->pending = nullptr;
    return error;
}

static mapped_file_status stage_write(operation *op, const uint8_t *word, size_t size)
{
    mapped_file *f = op->object;
    staging_file *b = &f->staging;
    // A refresh onto an unrelated source must not reuse the old source's
    // recovery image as writable scratch. Keep it locked until replacement.
    if (b->valid && !same_identity(&op->initial, &f->synchronized_source)) {
        publish_second(0, nullptr);
        op->error = unmap_native(&b->view);
        if (!op->error) op->error = lock_backup(b->view.file);
        if (op->error) return MAPPED_FILE_BACKUP_FAILED;
        b->previous = b->view.file;
        b->previous_version = b->view.baseline;
        b->view = (entry){.file = -1, .writable = true};
        b->valid = false;
    }
    bool fresh = b->view.file == -1;
    uint32_t error = fresh ? create_backup(f) : 0;
    // A fresh-path refusal may be fixed by the caller without refreshing the source.
    if (error && b->view.file == -1) {
        uint32_t cleanup = end_replacement(b, false);
        uint32_t guard = close_backup_guard(b);
        init_staging(b);
        b->deferred_cleanup_error = cleanup ? cleanup : guard;
        b->failed = b->deferred_cleanup_error != 0;
        op->error = error;
        return MAPPED_FILE_BACKUP_FAILED;
    }
    op->backup_started = true;
    if (fresh) (void)TEST_FAIL("backup_created", 0, size);
    if (!error) error = lock_backup(b->view.file);
    if (!error) op->backup_locked = true;
    metadata actual = {0};
    if (!error) error = check_backup(f, b->view.baseline.size, true, &actual);
    bool rebuild = fresh || f->rebuild_stage || !same_version(&op->initial, &f->synchronized_source);
    if (!error) {
        if (size != actual.size) error = resize_view(op, &b->view, size, true);
        else if (size && !b->view.bytes) {
            error = map_native(&b->view, size);
            if (!error) publish_second(0, &b->view);
        }
    }
    if (error) { op->error = error; return MAPPED_FILE_BACKUP_FAILED; }

    (void)TEST_FAIL("backup_building", 0, size);
    if (!rebuild && op->thread_count > 1) {
        parallel_copy(op, true);
        if (op->status) return op->status;
    } else build_image(op, word, rebuild, size);
    if (TEST_FAIL("copy", size, size)) { op->error = io_error(); return MAPPED_FILE_BACKUP_FAILED; }
    error = flush_publication(&b->view, rebuild ? 0 : op->begin, rebuild ? size : op->end);
    if (!error) error = TEST_FAIL("backup_sync", 0, size) ? io_error() : sync_native(&b->view);
    if (!error && b->pending) {
        // Recheck both names after copying and flushing, while the source
        // and backup locks are held. Publication still waits for directory sync.
        mapped_file_status status = check_scope(op, &actual, &op->error);
        if (status) return status;
        error = check_backup(f, size, false, &actual);
        if (!error) error = inspect_backup_path(f->backup, &actual);
        if (!error && !same_version(&actual, &b->previous_version)) error = io_error();
        if (!error) error = TEST_FAIL("backup_replace", 0, size) ? io_error() : replace_backup_native(f);
        if (!error) error = end_replacement(b, true);
    }
    if (!error && fresh) error = sync_backup(b);
    if (!error) error = check_backup(f, size, false, &actual);
    if (error) { op->error = error; return MAPPED_FILE_BACKUP_FAILED; }
    b->view.baseline = actual;
    b->valid = true;
    (void)TEST_FAIL("backup_synced", 0, size);
    return MAPPED_FILE_OK;
}

static uint32_t publish(operation *op, const uint8_t *word, size_t size)
{
    entry *e = &op->object->cached;
    const uint8_t *backup = op->object->staging.view.bytes;
    if (size > op->expected_size) {
        uint32_t error = resize_view(op, e, size, true);
        if (error) return error;
    }
    if (op->kind == patching) {
        store_patch(op, word, false);
    } else if (op->thread_count > 1) {
        op->publication = uncertain;
        parallel_copy(op, false);
        if (op->status) return io_error();
        op->publication = size < op->expected_size ? incomplete : published;
    } else {
        const write_plan *plan = &op->plan;
        for (size_t i = 0; i < plan->count;) {
            const write_piece *p = &plan->pieces[i++];
            size_t begin = p->dest, end = begin + p->count;
            while (i < plan->count && plan->pieces[i].dest == end) end += plan->pieces[i++].count;
            op->publication = uncertain;
            memcpy(e->bytes + begin, backup + begin, end - begin);
            op->publication = i < plan->count || size < op->expected_size ? incomplete : published;
            if (TEST_FAIL("between_moves", begin, end - begin)) return io_error();
        }
    }
    (void)TEST_FAIL("before_flush", 0, 0);
    uint32_t error = flush_publication(e, op->begin, op->end);
    if (error) { op->publication = uncertain; return error; }
    if (size < op->expected_size) {
        error = resize_view(op, e, size, false);
        if (error) return error;
    }
    error = TEST_FAIL("descriptor_sync", 0, 0) ? io_error() : sync_native(e);
    if (error) op->publication = uncertain;
    return error;
}

static void fail(operation *op, mapped_file_status s, uint32_t error)
{
    if (!op->status) {
        op->status = s;
        op->error = error;
    }
}

static void report_fault(operation *op)
{
    lock(&queue);
    op->faulted = true;
    fail(op, MAPPED_FILE_FAULT, 0);
    unlock(&queue);
}

static void callback_failure(operation *op, mapped_file_status s)
{
    uint32_t error = s == MAPPED_FILE_OUT_OF_MEMORY ? memory_error() :
        (s == MAPPED_FILE_IO_ERROR ? native_error() : 0);
    if (s == MAPPED_FILE_PARTIAL_WRITE || s == MAPPED_FILE_WRITE_UNCONFIRMED ||
        s == MAPPED_FILE_BACKUP_FAILED || s == MAPPED_FILE_BACKUP_CLEANUP_FAILED ||
        s == MAPPED_FILE_GUARD_FAILED || s == MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED)
        s = MAPPED_FILE_INVALID_ARGUMENT;
    if (op->thread_count > 1) lock(&queue);
    op->callback_failed = true;
    fail(op, s, error);
    if (op->thread_count > 1) unlock(&queue);
}

static void perform(operation *op, size_t index)
{
    if (op->copying) {
        copy_partition(op, index);
        return;
    }
    if (op->kind != reading) {
        size_t size = op->kind == patching ? op->expected_size : op->plan.size;
        uint8_t word[8] = {0};
        if (op->kind == patching) {
            op->begin = op->offset - op->offset % op->width;
            op->end = op->begin + op->width;
            memcpy(word, op->object->cached.bytes + op->begin, op->width);
            memcpy(word + (op->offset - op->begin), op->patch, op->count);
        } else if (op->plan.count) {
            const write_piece *first = op->plan.pieces, *last = first + op->plan.count - 1;
            op->begin = first->dest;
            op->end = last->dest + last->count;
        }
        op->status = stage_write(op, word, size);
        if (op->status) return;
        if (TEST_FAIL("ready", 0, 0)) {
            fail(op, MAPPED_FILE_IO_ERROR, io_error());
            return;
        }
        metadata actual = {0};
        op->status = check_scope(op, &actual, &op->error);
        if (op->status) return;
        uint32_t error = check_backup(op->object, size, true, &actual);
        if (error) { fail(op, MAPPED_FILE_BACKUP_FAILED, error); return; }
        (void)TEST_FAIL("editing", 0, 0);
        error = publish(op, word, size);
        if (error) { fail(op, MAPPED_FILE_IO_ERROR, error); return; }
        error = check_backup(op->object, size, true, &actual);
        if (error) {
            op->publication = uncertain;
            fail(op, MAPPED_FILE_BACKUP_FAILED, error);
        } else (void)TEST_FAIL("source_synced", 0, size);
        return;
    }
    const entry *view = &op->object->cached;
    const batch_arena *batch = op->batch;
    const read_job *jobs = (const void *)(batch + 1);
    if (op->thread_count == 1) {
        // The caller owns the entire batch. Keep the same fault guard
        // and error handling, without claiming each job under the mutex.
        for (size_t i = 0; i < batch->count; ++i) {
            const read_job *job = &jobs[i];
            mapped_file_status s = job->invoke(view->bytes, view->mapped_size,
                                               batch_bytes(batch, job->args_from_end));
            if (s) {
                callback_failure(op, s);
                break;
            }
        }
        return;
    }
    // Each participant owns its first job even if another thread runs ahead.
    const size_t count = batch->count;
    size_t first = index, end = index + 1;
    for (;;) {
        for (size_t i = first; i < end; ++i) {
            if (atomic_load_explicit(&op->status, memory_order_acquire)) return;
            const read_job *job = &jobs[i];
            mapped_file_status s = job->invoke(view->bytes, view->mapped_size,
                                               batch_bytes(batch, job->args_from_end));
            if (s) {
                callback_failure(op, s);
                return;
            }
        }
        if (end == count || count == op->thread_count) return;
        // Dispatch already published the batch. Only the index needs to be unique.
        first = atomic_fetch_add_explicit(&op->next, op->read_chunk, memory_order_relaxed);
        if (first >= count) return;
        end = first + op->read_chunk;
        if (end > count) end = count;
    }
}

static void worker_ready(uint32_t error)
{
    inside = true;
    lock(&queue);
    if (error && !startup_error) startup_error = error;
    ++ready;
    notify(&changed);
    unlock(&queue);
}

static bool claim_work(worker *w, uint64_t *seen)
{
    lock(&queue);
    while (!w->retire && w->generation == *seen) wait_for(&w->wake, &queue);
    bool work = !w->retire;
    *seen = w->generation;
    unlock(&queue);
    return work;
}

static void acknowledge(operation *op)
{
    lock(&queue);
    if (!--op->pending) notify(&changed);
    unlock(&queue);
}

static void dispatch_workers(operation *op, size_t n)
{
    lock(&queue);
    op->pending = n - 1;
    for (size_t i = 0; i < n - 1; ++i) {
        worker *w = workers[i];
        w->job = op;
        ++w->generation;
        notify(&w->wake);
    }
    unlock(&queue);
}

static size_t read_chunk_size(size_t jobs, size_t participants)
{
    size_t chunk = jobs / participants / read_chunks_per_participant;
    if (!chunk) return 1;
    return chunk < maximum_read_chunk_jobs ? chunk : maximum_read_chunk_jobs;
}

static void schedule(operation *op)
{
    if (op->thread_count > op->batch->count) op->thread_count = op->batch->count;
    if (op->thread_count > 1) {
        op->read_chunk = read_chunk_size(op->batch->count, op->thread_count);
        atomic_store_explicit(&op->next, op->thread_count, memory_order_relaxed);
        dispatch_workers(op, op->thread_count);
    }
    guarded(op, 0);
}

static uint32_t retire_workers(worker **table, size_t keep)
{
    lock(&queue);
    for (size_t i = keep; i < started; ++i) {
        table[i]->retire = true;
        notify(&table[i]->wake);
    }
    unlock(&queue);
    while (started > keep) {
        worker *w = table[started - 1];
        uint32_t error = join_worker(w);
        // Inject the failure after joining so the test leaves no live worker.
        if (!error && TEST_FAIL("worker_join", w->index, 0)) error = io_error();
        if (error) { poisoned = true; return error; }
        free(w);
        --started;
    }
    ready = started; // No remaining worker can still be in its startup routine.
    return 0;
}

static uint32_t grow_pool(size_t wanted)
{
    if (wanted <= started) return 0;
    // One null terminator lets the fault handler scan a single snapshot.
    if (wanted >= (size_t)PTRDIFF_MAX / sizeof *workers) return memory_error();
    worker **next = malloc((wanted + 1) * sizeof *next);
    if (!next) return memory_error();
    if (started) memcpy(next, workers, started * sizeof *next);
    next[wanted] = nullptr;
    size_t original = started;
    uint32_t error = 0;
    while (!error && started < wanted) {
        worker *w = calloc(1, sizeof *w);
        if (!w) { error = memory_error(); break; }
        w->index = started + 1;
        error = TEST_FAIL("worker_start", w->index, 0) ? memory_error() : start_worker(w);
        if (error) free(w);
        else next[started++] = w;
    }
    lock(&queue);
    while (ready != started) wait_for(&changed, &queue);
    if (!error) error = startup_error;
    startup_error = 0;
    unlock(&queue);
    if (error) {
        // A failed expansion never publishes the new workers. Leave the
        // old pool usable unless a native join itself failed.
        uint32_t cleanup = retire_workers(next, original);
        if (!cleanup) {
            free(next);
            return error;
        }
        next[started] = nullptr;
        error = cleanup;
    }
    publish_workers(next);
    free(workers);
    workers = next;
    return error;
}

mapped_file_status mapped_file_executor_shutdown(void)
{
    if (inside) return MAPPED_FILE_NESTED;
    int old = enter();
    if (poisoned) return leave(old, MAPPED_FILE_INVALID_STATE, 0);
    publish_workers(nullptr);
    uint32_t error = retire_workers(workers, 0);
    if (!error) {
        free(workers);
        workers = nullptr;
    }
    if (!error) error = stop_signal();
    if (error) poisoned = true;
    return leave(old, error ? MAPPED_FILE_IO_ERROR : MAPPED_FILE_OK, error);
}


// Windows must repeat the open to check sharing restrictions.
static void probe_source(operation *op, bool write)
{
    mapped_file *f = op->object;
    entry *e = &f->cached;
#ifndef _WIN32
    if (!need_source_upgrade(e, write) && reuse_access(f, write)) return;
    f->validation.mode = attributes;
#endif
    (void)TEST_FAIL("source_probe", 0, 0);
    uint32_t error;
    intptr_t probe = -1;
    metadata actual = {0};
    error = open_native(f->path, write ? writable : readable, &probe, &actual);
    if (error) {
        uint32_t path_error = error;
        // A requested read/write open may fail even when the name is still
        // inspectable. Keep that native error if the identity still matches.
        if (!missing_path(error) && !actual.identified)
            path_error = inspect_path(f->path, &actual);
        if (missing_path(path_error) || different_identity(&actual, &e->baseline))
            fail(op, MAPPED_FILE_REPLACED, 0);
        else fail(op, native_io_status(error), error);
        return;
    }
    if (!same_identity(&actual, &e->baseline)) {
        close_native(probe);
        fail(op, MAPPED_FILE_REPLACED, 0);
        return;
    }
    if (reserved_file(&actual)) {
        close_native(probe);
        fail(op, MAPPED_FILE_INVALID_ARGUMENT, 0);
        return;
    }
    if (need_source_upgrade(e, write)) {
        error = unmap_native(e);
        if (error) {
            close_native(probe);
            f->state = refresh_required;
            fail(op, MAPPED_FILE_IO_ERROR, error);
            return;
        }
        close_native(e->file);
        e->file = probe;
        e->writable = write;
    } else close_native(probe);
#ifndef _WIN32
    f->validation = validated_access(actual, write ? writable : readable);
#endif
}

static void execute(operation *op)
{
    mapped_file *f = op->object;
    entry *e = &f->cached;
    bool write = op->kind != reading;
    uint32_t error = check_caller();
    if (error) { fail(op, MAPPED_FILE_GUARD_FAILED, error); return; }
    error = acquire_signal(op);
    if (error) { fail(op, MAPPED_FILE_IO_ERROR, error); return; }
    probe_source(op, write);
    if (op->status) return;
    metadata actual = {0};
    error = data_lock(e->file, true, write);
    if (error) { fail(op, MAPPED_FILE_IO_ERROR, error); return; }
    op->locked = true;
    op->status = inspect_current(f, e, &actual, &op->error);
    if (op->status) return;
    bool different_version = !same_version(&actual, &e->baseline);
    if (!same_version(&actual, &f->write_version)) f->write_stale = true;
    if (write && f->write_stale) {
        fail(op, MAPPED_FILE_CHANGED, 0);
        return;
    }
    if (different_version) {
        error = unmap_native(e);
        if (error) { f->state = refresh_required; fail(op, MAPPED_FILE_IO_ERROR, error); return; }
    }
    op->initial = actual;
    op->expected_size = actual.size;
    op->validated = true;
    op->status = preflight(op);
    if (op->status) {
        if (op->status == MAPPED_FILE_IO_ERROR || op->status == MAPPED_FILE_OUT_OF_MEMORY)
            op->error = native_error();
        return;
    }
    if (op->kind == editing) {
        error = prepare_copies(op);
        if (error) { fail(op, MAPPED_FILE_INVALID_STATE, error); return; }
    }
    error = install_handler(op);
    if (error) { fail(op, MAPPED_FILE_GUARD_FAILED, error); return; }
    if (!e->bytes && op->expected_size) {
        error = map_native(e, op->expected_size);
        if (error) { fail(op, MAPPED_FILE_IO_ERROR, error); return; }
        if (!write) (void)TEST_FAIL("read_map", 0, f->cached.mapped_size);
    }
    error = protect_source_view(e, write);
    if (error) { fail(op, MAPPED_FILE_IO_ERROR, error); return; }
    if (write) guarded(op, 0);
    else {
        if (TEST_FAIL("ready", 0, 0)) { fail(op, MAPPED_FILE_IO_ERROR, io_error()); return; }
        schedule(op);
    }
}

static void cleanup_error(operation *op, mapped_file_status status, uint32_t error)
{
    op->cleanup_failed = true;
    if (!op->status || op->status == MAPPED_FILE_FAULT || op->status == MAPPED_FILE_CHANGED ||
        status == MAPPED_FILE_GUARD_FAILED) {
        op->status = status;
        op->error = error;
    }
}

static void finish(operation *op, bool abnormal)
{
    lock(&queue);
    if (abnormal) fail(op, MAPPED_FILE_IO_ERROR, io_error());
    while (op->pending) wait_for(&changed, &queue);
    unlock(&queue);

    mapped_file *f = op->object;
    bool read = op->kind == reading;
    metadata actual = {0};
    uint32_t error = 0;
    if (op->validated) {
        mapped_file_status s = check_scope(op, &actual, &error);
        if (s == MAPPED_FILE_REPLACED) f->state = refresh_required;
        if (s == MAPPED_FILE_CHANGED) f->write_stale = true;
        if (s) {
            if (op->publication != untouched) {
                op->publication = uncertain;
                fail(op, s, error);
            } else if (!op->status || s == MAPPED_FILE_REPLACED ||
                       (!op->callback_failed && (op->status == MAPPED_FILE_FAULT || op->status == MAPPED_FILE_CHANGED))) {
                op->status = s;
                op->error = error;
            }
        }
    }
    if (!op->callback_failed && op->status == MAPPED_FILE_REPLACED) f->state = refresh_required;
    if (!op->callback_failed && op->status == MAPPED_FILE_CHANGED) f->write_stale = true;
    if (op->publication != untouched && op->status) {
        f->state = refresh_required;
        op->status = op->publication == incomplete ? MAPPED_FILE_PARTIAL_WRITE : MAPPED_FILE_WRITE_UNCONFIRMED;
    }
    bool committed = !op->status && op->publication == published;
    bool keep = !op->status && (read || keep_write_view());
    if (committed) {
        f->cached.baseline = actual;
        f->write_version = actual;
        f->synchronized_source = actual;
#ifndef _WIN32
        // Our own publication changes size and timestamps. Carry forward
        // access only when the confirmed file still has the same permissions.
        if (same_permissions(&f->validation.seen, &actual)) f->validation.seen = actual;
        else f->validation.mode = attributes;
#endif
        f->rebuild_stage = false;
    }
    uint32_t source_cleanup_error = retire_view(op, keep);
    if (source_cleanup_error) {
        f->state = refresh_required;
        if (!committed) cleanup_error(op, MAPPED_FILE_IO_ERROR, source_cleanup_error);
    }
    staging_file *b = &f->staging;
    uint32_t backup_cleanup_error = 0;
    if (op->backup_started && (!keep_write_view() || op->status))
        backup_cleanup_error = unmap_native(&b->view);
    if (op->backup_started && b->pending) {
        uint32_t rc = end_replacement(b, false);
        if (!backup_cleanup_error) backup_cleanup_error = rc;
    }
    if (op->backup_locked) {
        uint32_t rc = TEST_FAIL("backup_unlock", 0, 0) ? io_error() : data_lock(b->view.file, false, true);
        if (rc) {
            (void)unmap_native(&b->view);
            (void)close_native(b->view.file);
            b->view.file = -1;
        }
        if (!backup_cleanup_error) backup_cleanup_error = rc;
    }
    uint32_t guard_error = restore_handler(op);
    if (!guard_error) guard_error = release_signal(op);
    if (!committed && backup_cleanup_error) b->deferred_cleanup_error = backup_cleanup_error;
    if (committed && (source_cleanup_error || guard_error || backup_cleanup_error))
        fail(op, MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED,
             source_cleanup_error ? source_cleanup_error : (guard_error ? guard_error : backup_cleanup_error));
    if (guard_error) {
        mapped_file_status s = poisoned ? MAPPED_FILE_GUARD_FAILED : MAPPED_FILE_IO_ERROR;
        if (read) cleanup_error(op, s, guard_error);
        else fail(op, s, guard_error);
    }
    if (op->backup_started && op->status) {
        b->failed = true;
        // Some cleanup errors are known only after the lock or handler
        // release. Retire the failed stage even when publication committed.
        if (b->view.bytes) (void)unmap_native(&b->view);
    }
    if (keep && op->status) {
        error = discard_view(f);
        if (error) cleanup_error(op, MAPPED_FILE_IO_ERROR, error);
    }
    if (read && !op->status) {
        f->cached.baseline = actual;
        f->state = current_file;
    }
#ifndef _WIN32
    if (op->status) f->validation.mode = attributes;
#endif
    free(op->plan.allocation);
}

static mapped_file_status run(const operation *request, size_t retries, mapped_file_status submission)
{
    mapped_file *f = request->object;
    bool read = request->kind == reading;
    mapped_file_status status = submission;
    if (!status && inside) status = MAPPED_FILE_NESTED;
    if (!status && (!f || (read && !request->thread_count)))
        status = MAPPED_FILE_INVALID_ARGUMENT;
    if (status) {
        release_batch(request);
        return status == MAPPED_FILE_OUT_OF_MEMORY ? no_memory() : status;
    }
    int old = enter();
    if (poisoned || f->state == refresh_required)
        return leave_execution(request, old, MAPPED_FILE_INVALID_STATE, 0);
    if (request->kind == patching ? !request->count : !request->batch || !request->batch->count)
        return leave_execution(request, old, MAPPED_FILE_OK, 0);
    if (!read && (!f->backup || f->staging.failed))
        return leave_execution(request, old, MAPPED_FILE_INVALID_STATE, 0);

    uint32_t setup_error = 0;
    mapped_file_status setup = prepare_signal(request, &setup_error);
    if (!setup && read) {
        size_t participants = request->thread_count;
        if (participants > request->batch->count) participants = request->batch->count;
        setup_error = grow_pool(participants - 1);
        if (setup_error) setup = native_io_status(setup_error);
    }
    if (setup == MAPPED_FILE_REPLACED) {
        f->state = refresh_required;
        (void)discard_view(f);
    }
    if (setup || setup_error)
        return leave_execution(request, old, setup ? setup : MAPPED_FILE_IO_ERROR, setup_error);
    for (;;) {
        uint32_t error = resume_read(f);
        if (error) return leave_execution(request, old, MAPPED_FILE_IO_ERROR, error);
        operation op = *request;
        attempt(&op, old);
        if (!retries || !read || f->state == refresh_required || op.cleanup_failed || op.callback_failed ||
            (op.status != MAPPED_FILE_CHANGED && !(op.faulted && op.status == MAPPED_FILE_FAULT)))
            return leave_execution(request, old, op.status, op.error);
        --retries;
    }
}

mapped_file_status mapped_file_execute_read_batch(mapped_file *file, mapped_read_batch *batch,
                                                  size_t max_retries, size_t thread_count)
{
    if (!batch) return MAPPED_FILE_INVALID_ARGUMENT;
    operation op = {.kind = reading, .object = file, .batch = batch->private_arena,
                    .return_arena = batch->reuse ? &batch->private_arena : nullptr,
                    .thread_count = thread_count};
    mapped_file_status submission = batch->private_status;
    *batch = (mapped_read_batch){.reuse = batch->reuse};
    return run(&op, max_retries, submission);
}

mapped_file_status mapped_file_execute_edit_batch(mapped_file *file, mapped_edit_batch *batch)
{
    if (!batch) return MAPPED_FILE_INVALID_ARGUMENT;
    operation op = {.kind = editing, .object = file, .batch = batch->private_arena,
                    .return_arena = batch->reuse ? &batch->private_arena : nullptr};
    mapped_file_status submission = batch->private_status;
    *batch = (mapped_edit_batch){.reuse = batch->reuse};
    return run(&op, 0, submission);
}

mapped_file_status mapped_file_execute_atomic_overwrite(mapped_file *file,
    uint64_t offset, const void *source, size_t count)
{
    if (count && (!source || offset > PTRDIFF_MAX || count > 8)) return MAPPED_FILE_INVALID_ARGUMENT;
    operation op = {.kind = patching, .object = file, .offset = (size_t)offset, .count = count};
    if (count) memcpy(op.patch, source, count);
    return run(&op, 0, MAPPED_FILE_OK);
}
