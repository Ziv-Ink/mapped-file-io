#if defined(__linux__)
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(_WIN32)
#define _WIN32_WINNT 0x0602
#define WIN32_LEAN_AND_MEAN
#endif

#include "mapped_file_io.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(MAPPED_FILE_IO_TEST_HOOKS)
#include "tests/test_hooks.h"
#define TEST_HOOK(point, address, size) mapped_test_hook(point, address, size)
#define TEST_FAILS(point, address, size) (TEST_HOOK(point, address, size) < 0)
#else
#define TEST_HOOK(point, address, size) 0
#define TEST_FAILS(point, address, size) 0
#endif

#if defined(_WIN32)
#include <windows.h>
#include <wchar.h>
#else
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/loader.h>
#include <poll.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#else
#include <sys/auxv.h>
#endif
#if defined(__ANDROID__)
#include <elf.h>
#endif
#endif

enum { cache_size = 10, checkpoint_count = 32 };

typedef struct write_session write_session;

// Native file, mapping, and synchronization primitives

#if defined(_WIN32)
typedef HANDLE file_handle;
typedef FILE_ID_INFO file_identity;
typedef CONDITION_VARIABLE condition;
static SRWLOCK pool_mutex = SRWLOCK_INIT;
static __declspec(thread) bool inside_read_scope;
static __declspec(thread) write_session *active_session;
#define INVALID_FILE INVALID_HANDLE_VALUE

static void lock_pool(void) { AcquireSRWLockExclusive(&pool_mutex); }
static void unlock_pool(void) { ReleaseSRWLockExclusive(&pool_mutex); }
static bool init_condition(condition *value) { InitializeConditionVariable(value); return true; }
static void wait_pool(condition *value) { SleepConditionVariableSRW(value, &pool_mutex, INFINITE, 0); }
static void notify_pool(condition *value) { WakeAllConditionVariable(value); }
static void close_file(file_handle file) { CloseHandle(file); }

static bool same_file(const file_identity *left, const file_identity *right)
{
    return left->VolumeSerialNumber == right->VolumeSerialNumber &&
           memcmp(left->FileId.Identifier, right->FileId.Identifier,
                  sizeof(left->FileId.Identifier)) == 0;
}

static int open_windows_file(const char *path, DWORD access, DWORD flags,
                             file_handle *file, file_identity *identity)
{
    const bool checking_identity = access == FILE_READ_ATTRIBUTES;
    const int open_failure = checking_identity ? MAPPED_ERR_IO : MAPPED_ERR_OPEN;
    const int wrong_file = checking_identity ? MAPPED_ERR_FILE_CHANGED : MAPPED_ERR_OPEN;
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (length <= 0) {
        return MAPPED_ERR_INVALID_ARGUMENT;
    }
    wchar_t *wide = malloc((size_t)length * sizeof(*wide));
    if (!wide) {
        return MAPPED_ERR_IO;
    }
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, length)) {
        free(wide);
        return MAPPED_ERR_INVALID_ARGUMENT;
    }
    const DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE opened = CreateFileW(wide, access, sharing, NULL, OPEN_EXISTING, flags, NULL);
    const DWORD error = opened == INVALID_FILE ? GetLastError() : ERROR_SUCCESS;
    free(wide);
    if (opened == INVALID_FILE) {
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ||
            error == ERROR_DIRECTORY) {
            return wrong_file;
        }
        return open_failure;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileType(opened) != FILE_TYPE_DISK) {
        close_file(opened);
        return wrong_file;
    }
    if (!GetFileInformationByHandle(opened, &info)) {
        close_file(opened);
        return open_failure;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        close_file(opened);
        return wrong_file;
    }
    if (!GetFileInformationByHandleEx(opened, FileIdInfo, identity, sizeof(*identity))) {
        close_file(opened);
        return open_failure;
    }
    *file = opened;
    return MAPPED_OK;
}

static int open_file(const char *path, bool write, file_handle *file, file_identity *identity)
{
    const DWORD access = write ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    const DWORD flags = write ? FILE_FLAG_OVERLAPPED : 0;
    return open_windows_file(path, access, flags, file, identity);
}

static bool file_size(file_handle file, int64_t *size)
{
    LARGE_INTEGER extent;
    if (!GetFileSizeEx(file, &extent) || extent.QuadPart < 0) {
        return false;
    }
    *size = extent.QuadPart;
    return true;
}

static void *map_region(file_handle file, int64_t offset, size_t size, bool write)
{
    if (TEST_FAILS(TEST_MAP, NULL, write)) {
        return NULL;
    }
    HANDLE section = CreateFileMappingW(file, NULL, write ? PAGE_READWRITE : PAGE_READONLY,
                                        0, 0, NULL);
    if (!section) {
        return NULL;
    }
    const uint64_t start = (uint64_t)offset;
    void *data = MapViewOfFile(section, write ? FILE_MAP_WRITE : FILE_MAP_READ,
                               (DWORD)(start >> 32), (DWORD)start, size);
    CloseHandle(section);
    return data;
}

static bool remove_view(const uint8_t *data, size_t size)
{
    (void)size;
    if (data && TEST_FAILS(TEST_UNMAP, data, size)) {
        return false;
    }
    return !data || UnmapViewOfFile(data);
}

#else
typedef int file_handle;
typedef struct {
    dev_t device;
    ino_t inode;
} file_identity;
typedef pthread_cond_t condition;
static pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local bool inside_read_scope;
static _Thread_local write_session *active_session;
#define INVALID_FILE (-1)

static void lock_pool(void) { pthread_mutex_lock(&pool_mutex); }
static void unlock_pool(void) { pthread_mutex_unlock(&pool_mutex); }
static bool init_condition(condition *value) { return pthread_cond_init(value, NULL) == 0; }
static void wait_pool(condition *value) { pthread_cond_wait(value, &pool_mutex); }
static void notify_pool(condition *value) { pthread_cond_broadcast(value); }
static void close_file(file_handle file) { close(file); }

static bool same_file(const file_identity *left, const file_identity *right)
{
    return left->device == right->device && left->inode == right->inode;
}

static bool file_stat(file_handle file, struct stat *info)
{
    int result;
    do {
        result = fstat(file, info);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

static int open_file(const char *path, bool write, file_handle *file, file_identity *identity)
{
    int opened;
    do {
        opened = open(path, (write ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NONBLOCK);
    } while (opened < 0 && errno == EINTR);
    if (opened < 0) {
        return MAPPED_ERR_OPEN;
    }
    struct stat info;
    if (!file_stat(opened, &info) || !S_ISREG(info.st_mode)) {
        close_file(opened);
        return MAPPED_ERR_OPEN;
    }
    *identity = (file_identity){info.st_dev, info.st_ino};
    *file = opened;
    return MAPPED_OK;
}

static bool file_size(file_handle file, int64_t *size)
{
    struct stat info;
    if (!file_stat(file, &info) || info.st_size < 0) {
        return false;
    }
    *size = info.st_size;
    return true;
}

static void *map_region(file_handle file, int64_t offset, size_t size, bool write)
{
    if (TEST_FAILS(TEST_MAP, NULL, write)) {
        return NULL;
    }
    const int protection = write ? PROT_READ | PROT_WRITE : PROT_READ;
    void *address = mmap(NULL, size, protection, MAP_SHARED, file, (off_t)offset);
    return address == MAP_FAILED ? NULL : address;
}

static bool remove_view(const uint8_t *data, size_t size)
{
    if (data && TEST_FAILS(TEST_UNMAP, data, size)) {
        return false;
    }
    return !data || munmap((void *)data, size) == 0;
}

#endif

// Mapped-memory fault protection

typedef int (*guarded_operation)(const uint8_t *, size_t, void *);

#if defined(_WIN32)
static int exception_filter(const EXCEPTION_POINTERS *exception, const uint8_t *data, size_t size)
{
    const EXCEPTION_RECORD *record = exception->ExceptionRecord;
    if (record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR && record->NumberParameters >= 2) {
        const uintptr_t address = record->ExceptionInformation[1];
        const uintptr_t base = (uintptr_t)data;
        if (address >= base && address - base < size) {
            return EXCEPTION_EXECUTE_HANDLER;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static int reserve_guard(void) { return 0; }
static void release_guard(int guard) { (void)guard; }

static int guarded_call(int guard, const uint8_t *data, size_t size,
                        guarded_operation operation, void *args)
{
    (void)guard;
    __try {
        const int status = operation(data, size, args);
        return status >= 0 ? status : MAPPED_ERR_INVALID_ARGUMENT;
    } __except (exception_filter(GetExceptionInformation(), data, size)) {
        return MAPPED_ERR_MAPPING_FAULT;
    }
}
int mapped_read_scope_filter(const EXCEPTION_POINTERS *exception,
                             const mapped_read_scope_state *scope)
{
    return exception_filter(exception, scope->checkpoint.data, scope->checkpoint.size);
}
#else
typedef struct {
    _Atomic(pthread_t) owner;
    _Atomic(mapped_read_checkpoint *) context;
} checkpoint_slot;

static checkpoint_slot checkpoints[checkpoint_count];
static pthread_once_t protection_once = PTHREAD_ONCE_INIT;
static bool protection_installed;

#if defined(__ANDROID__)
typedef void (*crash_handler)(int, siginfo_t *, void *);
static _Atomic(crash_handler) android_crash_handler;

// Android's debuggerd handler lives in the system ELF interpreter, which
// Bionic may not report through dladdr(). Application handlers are separate.
static bool android_system_handler(const struct sigaction *action)
{
    if (action->sa_handler == SIG_IGN || (action->sa_flags & SA_SIGINFO) == 0 ||
        (action->sa_flags & SA_RESETHAND) != 0 || !atomic_is_lock_free(&android_crash_handler)) {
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

static bool mapping_signal(const siginfo_t *info, const void *context)
{
    if (info->si_code == BUS_ADRERR) {
        return true;
    }
#if defined(__APPLE__)
    if (info->si_code != BUS_ADRALN || !context) {
        return false;
    }
    const mcontext_t machine = ((const ucontext_t *)context)->uc_mcontext;
    if (!machine) {
        return false;
    }
#if defined(__aarch64__)
    const unsigned esr = machine->__es.__esr;
    const unsigned fault_status = esr & 0x3fU;
    return (esr >> 26) == 0x24 && fault_status >= 0x04 && fault_status <= 0x07;
#elif defined(__x86_64__)
    return machine->__es.__trapno == 14;
#endif
#else
    (void)context;
#endif
    return false;
}

static void sigbus_handler(int signal_number, siginfo_t *info, void *context)
{
    if (info && mapping_signal(info, context)) {
        const pthread_t thread = pthread_self();
        const uintptr_t address = (uintptr_t)info->si_addr;
        for (size_t index = 0; index < checkpoint_count; ++index) {
            checkpoint_slot *slot = &checkpoints[index];
            if (atomic_load(&slot->owner) == thread) {
                mapped_read_checkpoint *current = atomic_load(&slot->context);
                if (current) {
                    const uintptr_t base = (uintptr_t)current->data;
                    if (address >= base && address - base < current->size) {
                        siglongjmp(current->jump, 1);
                    }
                }
                break;
            }
        }
    }

#if defined(__ANDROID__)
    crash_handler previous = atomic_load(&android_crash_handler);
    if (previous) {
        previous(signal_number, info, context);
        return;
    }
#endif

    struct sigaction action = {0};
    action.sa_handler = SIG_DFL;
    sigset_t mask;
    if (sigemptyset(&action.sa_mask) == 0 && sigemptyset(&mask) == 0 &&
        sigaddset(&mask, signal_number) == 0 && sigaction(signal_number, &action, NULL) == 0 &&
        raise(signal_number) == 0) {
        pthread_sigmask(SIG_UNBLOCK, &mask, NULL);
    }
    _exit(128 + signal_number);
}

static void install_protection(void)
{
    struct sigaction previous;
    if (!atomic_is_lock_free(&checkpoints[0].owner) ||
        !atomic_is_lock_free(&checkpoints[0].context) ||
        sigaction(SIGBUS, NULL, &previous) != 0) {
        return;
    }

    struct sigaction action = {0};
    if (previous.sa_handler == SIG_DFL) {
        action.sa_flags = SA_SIGINFO;
        if (sigemptyset(&action.sa_mask) != 0) {
            return;
        }
    } else {
#if defined(__ANDROID__)
        if (!android_system_handler(&previous)) {
            return;
        }
        atomic_store(&android_crash_handler, previous.sa_sigaction);
        action = previous;
#else
        return;
#endif
    }
    action.sa_sigaction = sigbus_handler;
    protection_installed = sigaction(SIGBUS, &action, NULL) == 0;
}

static int reserve_guard(void)
{
    sigset_t mask;
    if (pthread_sigmask(SIG_SETMASK, NULL, &mask) != 0 || sigismember(&mask, SIGBUS) != 0 ||
        pthread_once(&protection_once, install_protection) != 0 || !protection_installed) {
        return MAPPED_ERR_PROTECTION;
    }

    const pthread_t thread = pthread_self();
    for (size_t index = 0; index < checkpoint_count; ++index) {
        checkpoint_slot *slot = &checkpoints[index];
        pthread_t vacant = (pthread_t)0;
        if (atomic_compare_exchange_strong(&slot->owner, &vacant, thread)) {
            return (int)index;
        }
    }
    return MAPPED_ERR_PROTECTION;
}

static void release_guard(int guard)
{
    atomic_store(&checkpoints[guard].context, NULL);
    atomic_store(&checkpoints[guard].owner, (pthread_t)0);
}

static int guarded_call(int guard, const uint8_t *data, size_t size,
                        guarded_operation operation, void *args)
{
    checkpoint_slot *slot = &checkpoints[guard];
    mapped_read_checkpoint current = {.data = data, .size = size};
    int status;
    if (sigsetjmp(current.jump, 1) == 0) {
        atomic_store(&slot->context, &current);
        const int result = operation(data, size, args);
        status = result >= 0 ? result : MAPPED_ERR_INVALID_ARGUMENT;
    } else {
        status = MAPPED_ERR_MAPPING_FAULT;
    }
    atomic_store(&slot->context, NULL);
    return status;
}
#endif

// Mapping pool and file admission

static int make_view(file_handle file, const uint8_t **data, size_t *size)
{
    int64_t extent;
    if (!file_size(file, &extent) || extent > PTRDIFF_MAX) {
        return MAPPED_ERR_MAP;
    }
    *size = (size_t)extent;
    *data = *size == 0 ? NULL : map_region(file, 0, *size, false);
    return *data || *size == 0 ? MAPPED_OK : MAPPED_ERR_MAP;
}

typedef enum {
    VIEW_EMPTY,
    VIEW_BUILDING,
    VIEW_READY,
    VIEW_RETIRED,
    VIEW_UNMAPPING,
    VIEW_FAILED
} view_state;

typedef struct {
    condition changed;
    bool occupied;
    bool evicting;
    file_identity identity;
    file_handle file;
    size_t users;
    size_t active_readers;
    size_t waiting_writers;
    bool writing;
    uint64_t last_used;
    view_state state;
    const uint8_t *data;
    size_t size;
    size_t pins;
#if !defined(_WIN32)
    size_t native_users;
    bool native_transition;
    bool native_broken;
#endif
} file_entry;

static file_entry files[cache_size];
static uint64_t use_clock;
// Negative records a failed initialization. Successful conditions remain live.
static int pool_ready;

// Called with the pool mutex held and returns with it held.
static bool evict_file(file_entry *file)
{
    file->evicting = true;
    unlock_pool();
    (void)TEST_HOOK(TEST_EVICT_FILE, file, 0);
    const bool removed = remove_view(file->data, file->size);
    if (removed && file->file != INVALID_FILE) {
        close_file(file->file);
    }

    lock_pool();
    if (removed) {
        file->occupied = false;
        file->file = INVALID_FILE;
        file->data = NULL;
        file->size = 0;
        file->state = VIEW_EMPTY;
    } else {
        file->state = VIEW_FAILED;
    }
    file->evicting = false;
    notify_pool(&file->changed);
    return removed;
}

static int reserve_file(const file_identity *identity, file_handle *opened, file_entry **result)
{
    lock_pool();
    if (pool_ready == 0) {
        pool_ready = 1;
        for (size_t index = 0; index < cache_size; ++index) {
            if (!init_condition(&files[index].changed)) {
                pool_ready = -1;
                break;
            }
        }
    }
    if (pool_ready < 0) {
        unlock_pool();
        return MAPPED_ERR_IO;
    }

    for (;;) {
        file_entry *match = NULL;
        file_entry *vacant = NULL;
        file_entry *idle = NULL;
        for (size_t index = 0; index < cache_size; ++index) {
            file_entry *file = &files[index];
            if (!file->occupied) {
                vacant = file;
            } else if (same_file(&file->identity, identity)) {
                match = file;
                break;
            } else if (file->users == 0 && !file->evicting &&
                       (!idle || file->last_used < idle->last_used)) {
                idle = file;
            }
        }

        file_entry *entry = match;
        if (match) {
            if (match->evicting) {
                wait_pool(&match->changed);
                continue;
            }
#if !defined(_WIN32)
            if (match->native_broken) {
                if (match->users == 0 && evict_file(match)) {
                    continue;
                }
                unlock_pool();
                return MAPPED_ERR_LOCK;
            }
#endif
        } else if (vacant) {
            vacant->occupied = true;
            vacant->identity = *identity;
            vacant->file = INVALID_FILE;
            vacant->users = 0;
#if !defined(_WIN32)
            vacant->native_broken = false;
#endif
            entry = vacant;
        } else {
            if (!idle) {
                unlock_pool();
                return MAPPED_ERR_CAPACITY;
            }
            if (!evict_file(idle)) {
                unlock_pool();
                return MAPPED_ERR_MAP;
            }
            continue;
        }

        if (opened && entry->file == INVALID_FILE) {
            entry->file = *opened;
            *opened = INVALID_FILE;
        }
        ++entry->users;
        *result = entry;
        (void)TEST_HOOK(TEST_RESERVE_FILE, entry, 0);
        unlock_pool();
        return MAPPED_OK;
    }
}

static void release_file(file_entry *file)
{
    lock_pool();
    file->last_used = ++use_clock;
    --file->users;
    if (file->users == 0 && file->file == INVALID_FILE && file->state == VIEW_EMPTY) {
        file->occupied = false;
    }
#if !defined(_WIN32)
    if (file->users == 0 && file->native_broken) {
        (void)evict_file(file);
    }
#endif
    unlock_pool();
}

static void admit_read(file_entry *file)
{
    lock_pool();
    while (file->writing || file->waiting_writers != 0 ||
           file->state == VIEW_RETIRED || file->state == VIEW_UNMAPPING) {
        wait_pool(&file->changed);
    }
    ++file->active_readers;
    unlock_pool();
}

static void release_read(file_entry *file)
{
    lock_pool();
    if (--file->active_readers == 0) {
        notify_pool(&file->changed);
    }
    unlock_pool();
}

static void admit_writer(file_entry *file)
{
    lock_pool();
    ++file->waiting_writers;
    while (file->writing || file->active_readers != 0) {
        (void)TEST_HOOK(TEST_WRITER_WAITING, NULL, 0);
        wait_pool(&file->changed);
    }
    --file->waiting_writers;
    file->writing = true;
    unlock_pool();
}

static void release_writer(file_entry *file)
{
    lock_pool();
    file->writing = false;
    notify_pool(&file->changed);
    unlock_pool();
}

// Native file locks

#if defined(_WIN32)
static int lock_handle(file_handle handle, bool write)
{
    if (TEST_FAILS(TEST_LOCK, NULL, write)) {
        return MAPPED_ERR_LOCK;
    }
    OVERLAPPED operation = {0};
    const DWORD flags = write ? LOCKFILE_EXCLUSIVE_LOCK : 0;
    if (!LockFileEx(handle, flags, 0, MAXDWORD, MAXDWORD, &operation)) {
        DWORD transferred;
        if (GetLastError() != ERROR_IO_PENDING ||
            !GetOverlappedResult(handle, &operation, &transferred, TRUE)) {
            return MAPPED_ERR_LOCK;
        }
    }
    return MAPPED_OK;
}

static int unlock_handle(file_handle handle)
{
    if (TEST_FAILS(TEST_UNLOCK, NULL, 0)) {
        return MAPPED_ERR_LOCK;
    }
    OVERLAPPED operation = {0};
    return UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &operation) ? MAPPED_OK : MAPPED_ERR_LOCK;
}

static int lock_read(file_entry *file, file_handle *lease)
{
    const DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE handle = ReOpenFile(file->file, GENERIC_READ, sharing, FILE_FLAG_OVERLAPPED);
    if (handle == INVALID_FILE) {
        return MAPPED_ERR_OPEN;
    }
    const int status = lock_handle(handle, false);
    if (status != MAPPED_OK) {
        close_file(handle);
        return status;
    }
    *lease = handle;
    return MAPPED_OK;
}

static int unlock_read(file_entry *file, file_handle lease)
{
    (void)file;
    const int status = unlock_handle(lease);
    close_file(lease);
    return status;
}
#else
static int change_file_lock(file_handle file, short mode)
{
#if defined(F_OFD_SETLKW) && defined(F_OFD_SETLK)
    struct flock range = {0};
    range.l_type = mode;
    range.l_whence = SEEK_SET;
    const int command = mode == F_UNLCK ? F_OFD_SETLK : F_OFD_SETLKW;
    int result;
    do {
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
        const int injected = TEST_HOOK(mode == F_UNLCK ? TEST_UNLOCK : TEST_LOCK, NULL, mode);
        if (injected < 0) {
            result = -1;
            errno = -injected;
        } else
#endif
        {
            result = fcntl(file, command, &range);
        }
    } while (result < 0 && errno == EINTR);
    if (result == 0) {
        return MAPPED_OK;
    }
    return errno == EINVAL || errno == ENOTSUP ? MAPPED_ERR_UNSUPPORTED : MAPPED_ERR_LOCK;
#else
    (void)file;
    (void)mode;
    return MAPPED_ERR_UNSUPPORTED;
#endif
}

static int lock_read(file_entry *file, file_handle *lease)
{
    lock_pool();
    while (file->native_transition) {
        wait_pool(&file->changed);
    }
    if (file->native_broken) {
        unlock_pool();
        return MAPPED_ERR_LOCK;
    }
    if (file->native_users == 0) {
        file->native_transition = true;
        unlock_pool();
        const int status = change_file_lock(file->file, F_RDLCK);
        lock_pool();
        file->native_transition = false;
        notify_pool(&file->changed);
        if (status != MAPPED_OK) {
            unlock_pool();
            return status;
        }
    }
    ++file->native_users;
    *lease = file->file;
    unlock_pool();
    return MAPPED_OK;
}

static int unlock_read(file_entry *file, file_handle lease)
{
    lock_pool();
    if (--file->native_users != 0) {
        unlock_pool();
        return MAPPED_OK;
    }
    file->native_transition = true;
    unlock_pool();
    const int status = change_file_lock(lease, F_UNLCK);
    lock_pool();
    file->native_broken = status != MAPPED_OK;
    file->native_transition = false;
    notify_pool(&file->changed);
    unlock_pool();
    return status;
}
#endif

// Read views and recovery

enum { RETRY_AFTER_DRAIN = 1 };

static int pin_view(file_entry *file, file_handle lease, const uint8_t **data, size_t *size)
{
    lock_pool();
    while (file->state == VIEW_BUILDING) {
        wait_pool(&file->changed);
    }

    if (file->state == VIEW_RETIRED || file->state == VIEW_UNMAPPING) {
        unlock_pool();
        return RETRY_AFTER_DRAIN;
    }
    if (file->state == VIEW_FAILED) {
        unlock_pool();
        return MAPPED_ERR_MAP;
    }
    if (file->state == VIEW_EMPTY) {
        file->state = VIEW_BUILDING;
        unlock_pool();
        const uint8_t *new_data;
        size_t new_size;
        const int status = make_view(lease, &new_data, &new_size);
        lock_pool();
        if (status != MAPPED_OK) {
            file->state = VIEW_EMPTY;
            notify_pool(&file->changed);
            unlock_pool();
            return status;
        }
        file->data = new_data;
        file->size = new_size;
        file->state = VIEW_READY;
        notify_pool(&file->changed);
    }
    ++file->pins;
    *data = file->data;
    *size = file->size;
    unlock_pool();
    return MAPPED_OK;
}

static int finish_view(file_entry *file, int status)
{
    lock_pool();
    if (status == MAPPED_ERR_MAPPING_FAULT) {
        file->state = VIEW_RETIRED;
    } else if (file->state == VIEW_RETIRED && status >= 0) {
        status = MAPPED_ERR_VIEW_INVALIDATED;
    }

    --file->pins;
#if defined(_WIN32)
    const bool release_view = file->pins == 0;
#else
    const bool release_view = file->pins == 0 && file->state == VIEW_RETIRED;
#endif
    if (release_view) {
        file->state = VIEW_UNMAPPING;
        unlock_pool();
        const bool removed = remove_view(file->data, file->size);
        lock_pool();
        if (removed) {
            file->data = NULL;
            file->size = 0;
            file->state = VIEW_EMPTY;
        } else {
            file->state = VIEW_FAILED;
            if (status >= 0) {
                status = MAPPED_ERR_MAP;
            }
        }
        notify_pool(&file->changed);
    }
    unlock_pool();
    return status;
}

static int owner_read_begin(const char *path, mapped_read_scope_state *scope)
{
    if (!path || !path[0]) {
        return MAPPED_ERR_INVALID_ARGUMENT;
    }
    if (inside_read_scope || active_session) {
        return MAPPED_ERR_REENTRANT;
    }

    file_handle opened;
    file_identity identity;
    int status = open_file(path, false, &opened, &identity);
    if (status != MAPPED_OK) {
        return status;
    }

    file_entry *file;
    status = reserve_file(&identity, &opened, &file);
    if (opened != INVALID_FILE) {
        close_file(opened);
    }
    if (status != MAPPED_OK) {
        return status;
    }

    for (;;) {
        admit_read(file);
        file_handle lease;
        status = lock_read(file, &lease);
        if (status != MAPPED_OK) {
            release_read(file);
            break;
        }

        (void)TEST_HOOK(TEST_BEFORE_READ_PIN, NULL, 0);
        const uint8_t *data;
        size_t size;
        status = pin_view(file, lease, &data, &size);
        const bool retry = status == RETRY_AFTER_DRAIN;
        if (retry) {
            (void)TEST_HOOK(TEST_READ_RETRY, NULL, 0);
        }
        if (status == MAPPED_OK) {
            const int guard = reserve_guard();
            if (guard >= 0) {
                scope->checkpoint.data = data;
                scope->checkpoint.size = size;
                scope->file = file;
                scope->lease = lease;
                scope->guard = guard;
                inside_read_scope = true;
                return MAPPED_OK;
            }
            status = finish_view(file, guard);
        }
        const int cleanup = unlock_read(file, lease);
        release_read(file);
        if (status >= 0 && cleanup != MAPPED_OK) {
            status = cleanup;
        }
        if (!retry || cleanup != MAPPED_OK) {
            break;
        }
    }

    release_file(file);
    return status;
}

#if !defined(_WIN32)
static const uint8_t *owner_read_arm(mapped_read_scope_state *scope)
{
    atomic_store(&checkpoints[scope->guard].context, &scope->checkpoint);
    return scope->checkpoint.data;
}
#endif

static int owner_read_end(mapped_read_scope_state *scope)
{
    file_entry *file = scope->file;
    release_guard(scope->guard);
    inside_read_scope = false;
    const int status = finish_view(file, scope->result);
    const int cleanup = unlock_read(file, scope->lease);
    release_read(file);
    release_file(file);
    return status == MAPPED_OK ? cleanup : status;
}

// Write operations

typedef enum { OVERWRITE, INSERT, ERASE, ATOMIC_WRITE } edit_kind;

typedef struct {
    edit_kind kind;
    int64_t offset;
    const uint8_t *data;
    size_t size;
} edit_request;

struct write_session {
    file_entry *file;
    file_handle handle;
    const char *path;
    int64_t expected_size;
    int status;
    bool changed;
#if defined(_WIN32)
    uint8_t *write_view;
#endif
};

#if defined(_WIN32)
#if defined(MAPPED_FILE_IO_TEST_WRITE_FAULT)
void mapped_test_before_write_copy(const uint8_t *destination);
#endif

static int copy_overwrite(const uint8_t *view, size_t size, void *argument)
{
    const edit_request *edit = argument;
#if defined(MAPPED_FILE_IO_TEST_WRITE_FAULT)
    mapped_test_before_write_copy(view);
#endif
    memcpy((void *)view, edit->data, size);
    return MAPPED_OK;
}

static int finish_write_view(write_session *scope)
{
    if (!scope->write_view) {
        return MAPPED_OK;
    }
    const size_t size = (size_t)scope->expected_size;
    const bool flushed = !TEST_FAILS(TEST_FLUSH_VIEW, scope->write_view, size) &&
                         FlushViewOfFile(scope->write_view, size) != 0;
    const bool unmapped = remove_view(scope->write_view, size);
    if (unmapped) {
        scope->write_view = NULL;
    }
    if (!flushed) {
        return MAPPED_ERR_FLUSH_FAILED;
    }
    return unmapped ? MAPPED_OK : MAPPED_ERR_WRITE_UNCONFIRMED;
}
#endif

static int check_write_path(const char *path, const file_identity *identity)
{
    file_identity observed_identity;
#if defined(_WIN32)
    file_handle observed;
    const int status = open_windows_file(path, FILE_READ_ATTRIBUTES, FILE_FLAG_BACKUP_SEMANTICS,
                                         &observed, &observed_identity);
    if (status != MAPPED_OK) {
        return status;
    }
    close_file(observed);
#else
    struct stat info;
    int result;
    do {
        result = stat(path, &info);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        return errno == ENOENT || errno == ENOTDIR ? MAPPED_ERR_FILE_CHANGED : MAPPED_ERR_IO;
    }
    if (!S_ISREG(info.st_mode)) {
        return MAPPED_ERR_FILE_CHANGED;
    }
    observed_identity = (file_identity){info.st_dev, info.st_ino};
#endif
    return same_file(&observed_identity, identity) ? MAPPED_OK : MAPPED_ERR_FILE_CHANGED;
}

static bool path_matches(const char *path, const file_identity *identity)
{
#if defined(_WIN32)
    return check_write_path(path, identity) == MAPPED_OK;
#else
    file_handle observed;
    file_identity observed_identity;
    const int status = open_file(path, false, &observed, &observed_identity);
    if (status != MAPPED_OK) {
        return false;
    }
    close_file(observed);
    return same_file(&observed_identity, identity);
#endif
}

// The writer owns admission. No borrower can pin or replace this view.
static int discard_read_view(file_entry *file)
{
    if (!remove_view(file->data, file->size)) {
        return MAPPED_ERR_MAP;
    }
    lock_pool();
    file->data = NULL;
    file->size = 0;
    file->state = VIEW_EMPTY;
    unlock_pool();
    return MAPPED_OK;
}

static int transfer_at(file_handle file, int64_t offset, uint8_t *destination,
                       const uint8_t *source, size_t size, bool *changed)
{
    const size_t max_transfer = 1U << 30;
    while (size != 0) {
        const size_t requested = size < max_transfer ? size : max_transfer;
#if defined(_WIN32)
        const int injected = TEST_HOOK(TEST_TRANSFER, source, requested);
        if (injected < 0) {
            return MAPPED_ERR_IO;
        }
        const size_t native_size = injected > 0 && (size_t)injected < requested
                                   ? (size_t)injected : requested;
        const uint64_t start = (uint64_t)offset;
        OVERLAPPED operation = {0};
        operation.Offset = (DWORD)start;
        operation.OffsetHigh = (DWORD)(start >> 32);
        DWORD transferred = 0;
        const BOOL started = source ? WriteFile(file, source, (DWORD)native_size, NULL, &operation)
                                    : ReadFile(file, destination, (DWORD)native_size, NULL, &operation);
        if ((!started && GetLastError() != ERROR_IO_PENDING) ||
            !GetOverlappedResult(file, &operation, &transferred, TRUE)) {
            if (source && transferred != 0) {
                *changed = true;
            }
            return MAPPED_ERR_IO;
        }
#else
        ssize_t transferred;
        do {
            size_t native_size = requested;
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
            const int injected = TEST_HOOK(TEST_TRANSFER, source, requested);
            if (injected < 0) {
                transferred = -1;
                errno = -injected;
                continue;
            }
            if (injected > 0 && (size_t)injected < requested) {
                native_size = (size_t)injected;
            }
#endif
            transferred = source ? pwrite(file, source, native_size, (off_t)offset)
                                 : pread(file, destination, native_size, (off_t)offset);
        } while (transferred < 0 && errno == EINTR);
        if (transferred < 0) {
            return MAPPED_ERR_IO;
        }
#endif
        if (transferred == 0) {
            return MAPPED_ERR_IO;
        }
        const size_t count = (size_t)transferred;
        if (source) {
            *changed = true;
            source += count;
        } else {
            destination += count;
        }
        offset += (int64_t)count;
        size -= count;
    }
    return MAPPED_OK;
}

static int resize_file(file_handle file, int64_t previous_size, int64_t size, bool *changed)
{
    if (TEST_FAILS(TEST_RESIZE, NULL, 0)) {
        return MAPPED_ERR_IO;
    }
#if defined(_WIN32)
    LARGE_INTEGER extent;
    extent.QuadPart = size;
    if (!SetFilePointerEx(file, extent, NULL, FILE_BEGIN)) {
        return MAPPED_ERR_IO;
    }
    const bool success = SetEndOfFile(file) != 0;
#else
    int result;
    do {
        result = ftruncate(file, (off_t)size);
    } while (result != 0 && errno == EINTR);
    const bool success = result == 0;
#endif
    if (success) {
        *changed = true;
        return MAPPED_OK;
    }

    int64_t observed;
    if (!file_size(file, &observed) || observed != previous_size) {
        *changed = true;
    }
    return MAPPED_ERR_IO;
}

static int flush_file(file_handle file)
{
    if (TEST_FAILS(TEST_FLUSH_FILE, NULL, 0)) {
        return MAPPED_ERR_FLUSH_FAILED;
    }
#if defined(_WIN32)
    return FlushFileBuffers(file) ? MAPPED_OK : MAPPED_ERR_FLUSH_FAILED;
#else
    int result;
    do {
        result = fsync(file);
    } while (result != 0 && errno == EINTR);
    return result == 0 ? MAPPED_OK : MAPPED_ERR_FLUSH_FAILED;
#endif
}

enum { move_chunk_size = 65536 };

static int move_suffix(file_handle file, int64_t source, int64_t destination,
                       int64_t length, bool *changed)
{
    uint8_t buffer[move_chunk_size];
    const bool backward = destination > source;
    while (length != 0) {
        const size_t count = length > move_chunk_size ? move_chunk_size : (size_t)length;
        const int64_t position = backward ? length - (int64_t)count : 0;
        int status = transfer_at(file, source + position, buffer, NULL, count, changed);
        if (status != MAPPED_OK) {
            return status;
        }
        status = transfer_at(file, destination + position, NULL, buffer, count, changed);
        if (status != MAPPED_OK) {
            return status;
        }
        if (!backward) {
            source += (int64_t)count;
            destination += (int64_t)count;
        }
        length -= (int64_t)count;
    }
    return MAPPED_OK;
}

#if defined(_WIN32)
static int zero_gap(file_handle file, int64_t offset, int64_t end, bool *changed)
{
    static const uint8_t zeros[move_chunk_size] = {0};
    while (offset < end) {
        const int64_t remaining = end - offset;
        const size_t count = remaining > move_chunk_size ? move_chunk_size : (size_t)remaining;
        const int status = transfer_at(file, offset, NULL, zeros, count, changed);
        if (status != MAPPED_OK) {
            return status;
        }
        offset += (int64_t)count;
    }
    return MAPPED_OK;
}
#endif

static int apply_regular_edit(file_handle file, const edit_request *edit,
                              int64_t initial_size, int64_t final_size, bool *changed)
{
    const int64_t count = (int64_t)edit->size;
    if (edit->kind == INSERT) {
        int status = resize_file(file, initial_size, final_size, changed);
        if (status != MAPPED_OK) {
            return status;
        }
        status = move_suffix(file, edit->offset, edit->offset + count,
                             initial_size - edit->offset, changed);
        if (status != MAPPED_OK) {
            return status;
        }
    } else if (edit->kind == ERASE) {
        const int64_t source = edit->offset + count;
        const int status = move_suffix(file, source, edit->offset, initial_size - source, changed);
        if (status != MAPPED_OK) {
            return status;
        }
        return resize_file(file, initial_size, final_size, changed);
    }
#if defined(_WIN32)
    else if (edit->offset > initial_size) {
        const int status = zero_gap(file, initial_size, edit->offset, changed);
        if (status != MAPPED_OK) {
            return status;
        }
    }
#endif
    return transfer_at(file, edit->offset, NULL, edit->data, edit->size, changed);
}

static size_t atomic_width(int64_t offset, size_t length)
{
    if (length <= 4U - (size_t)(offset % 4)) {
        return 4;
    }
    if (length <= 8U - (size_t)(offset % 8)) {
        return 8;
    }
    return 0;
}

static bool lock_free_word(size_t width)
{
#if defined(_WIN32)
    return width == sizeof(LONG) || width == sizeof(LONG64);
#else
    _Atomic(uint32_t) word32 = 0;
    _Atomic(uint64_t) word64 = 0;
    if (width == sizeof(uint32_t)) {
        return sizeof(word32) == width && _Alignof(_Atomic(uint32_t)) <= width &&
               atomic_is_lock_free(&word32);
    }
    return sizeof(word64) == width && _Alignof(_Atomic(uint64_t)) <= width &&
           atomic_is_lock_free(&word64);
#endif
}

static int64_t mapping_granularity(void)
{
#if defined(_WIN32)
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwAllocationGranularity;
#else
    return sysconf(_SC_PAGESIZE);
#endif
}

typedef struct {
    uint8_t bytes[8];
    size_t offset;
    size_t size;
    bool *changed;
} atomic_edit;

static int store_atomic_word(const uint8_t *address, size_t width, void *opaque)
{
    const atomic_edit *edit = opaque;
    (void)TEST_HOOK(TEST_ATOMIC_STORE, address, width);
#if defined(_WIN32)
    if (width == sizeof(LONG)) {
        volatile LONG *target = (volatile LONG *)address;
        LONG word;
        memcpy(&word, address, sizeof(word));
        memcpy((uint8_t *)&word + edit->offset, edit->bytes, edit->size);
        *edit->changed = true;
        InterlockedExchange(target, word);
    } else {
        volatile LONG64 *target = (volatile LONG64 *)address;
        LONG64 word;
        memcpy(&word, address, sizeof(word));
        memcpy((uint8_t *)&word + edit->offset, edit->bytes, edit->size);
        *edit->changed = true;
        InterlockedExchange64(target, word);
    }
#else
    if (width == sizeof(uint32_t)) {
        _Atomic(uint32_t) *target = (_Atomic(uint32_t) *)address;
        uint32_t word = atomic_load_explicit(target, memory_order_relaxed);
        memcpy((uint8_t *)&word + edit->offset, edit->bytes, edit->size);
        *edit->changed = true;
        atomic_store_explicit(target, word, memory_order_release);
    } else {
        _Atomic(uint64_t) *target = (_Atomic(uint64_t) *)address;
        uint64_t word = atomic_load_explicit(target, memory_order_relaxed);
        memcpy((uint8_t *)&word + edit->offset, edit->bytes, edit->size);
        *edit->changed = true;
        atomic_store_explicit(target, word, memory_order_release);
    }
#endif
    return MAPPED_OK;
}

static int apply_atomic_edit(file_handle file, const edit_request *edit, int64_t initial_size,
                             int64_t final_size, size_t width, bool *changed)
{
    const int64_t granularity = mapping_granularity();
    if (granularity < 8 || granularity % 8 != 0 || !lock_free_word(width)) {
        return MAPPED_ERR_UNSUPPORTED;
    }
    const int guard = reserve_guard();
    if (guard < 0) {
        return guard;
    }

    const size_t displacement = (size_t)(edit->offset % (int64_t)width);
    const int64_t word_start = edit->offset - (int64_t)displacement;
    const int64_t aligned_offset = word_start - word_start % granularity;
    const size_t word_in_view = (size_t)(word_start - aligned_offset);
    const size_t view_length = word_in_view + width;
    atomic_edit operation = {.offset = displacement, .size = edit->size, .changed = changed};
    memcpy(operation.bytes, edit->data, edit->size);

    int status = MAPPED_OK;
    if (final_size != initial_size) {
        status = resize_file(file, initial_size, final_size, changed);
#if defined(_WIN32)
        if (status == MAPPED_OK) {
            status = zero_gap(file, initial_size, final_size, changed);
        }
#endif
    }
    if (status == MAPPED_OK) {
        uint8_t *view = map_region(file, aligned_offset, view_length, true);
        if (!view) {
            status = MAPPED_ERR_MAP;
        } else {
            status = guarded_call(guard, view + word_in_view, width, store_atomic_word, &operation);
#if defined(_WIN32)
            if (status == MAPPED_OK && !FlushViewOfFile(view, view_length)) {
                status = MAPPED_ERR_FLUSH_FAILED;
            }
#endif
            if (!remove_view(view, view_length) && status == MAPPED_OK) {
                status = MAPPED_ERR_WRITE_UNCONFIRMED;
            }
        }
    }
    release_guard(guard);
    return status;
}

static bool calculate_edit_extent(const edit_request *edit, int64_t initial_size,
                                  int64_t *final_size, size_t *atomic_word_size)
{
    const int64_t count = (int64_t)edit->size;
    *final_size = initial_size;
    *atomic_word_size = 0;
    switch (edit->kind) {
        case OVERWRITE:
            if (initial_size < edit->offset + count) {
                *final_size = edit->offset + count;
            }
            break;
        case INSERT:
            if (edit->offset > initial_size || initial_size > INT64_MAX - count) {
                return false;
            }
            *final_size = initial_size + count;
            break;
        case ERASE:
            if (edit->offset + count > initial_size) {
                return false;
            }
            *final_size = initial_size - count;
            break;
        case ATOMIC_WRITE: {
            const size_t width = atomic_width(edit->offset, edit->size);
            if (width == 0) {
                return false;
            }
            const int64_t base = edit->offset - edit->offset % (int64_t)width;
            if (base > INT64_MAX - (int64_t)width) {
                return false;
            }
            if (initial_size < base + (int64_t)width) {
                *final_size = base + (int64_t)width;
            }
            *atomic_word_size = width;
            break;
        }
    }
    return true;
}

static int edit_locked(write_session *scope, const edit_request *edit)
{
    const int64_t initial_size = scope->expected_size;
    int64_t final_size;
    size_t atomic_word_size;
    if (!calculate_edit_extent(edit, initial_size, &final_size, &atomic_word_size)) {
        return MAPPED_ERR_INVALID_ARGUMENT;
    }
    const int path_status = check_write_path(scope->path, &scope->file->identity);
    if (path_status != MAPPED_OK) {
        return path_status;
    }

    if (initial_size != final_size) {
#if defined(_WIN32)
        const int flushed = finish_write_view(scope);
        if (flushed != MAPPED_OK) {
            return flushed;
        }
#endif
        const int status = discard_read_view(scope->file);
        if (status != MAPPED_OK) {
            return status;
        }
    }
#if defined(_WIN32)
    if (scope == active_session && edit->kind == OVERWRITE && initial_size == final_size &&
        initial_size <= PTRDIFF_MAX) {
        if (!scope->write_view) {
            scope->write_view = map_region(scope->handle, 0, (size_t)initial_size, true);
        }
        if (scope->write_view) {
            scope->changed = true;
            const int status = guarded_call(0, scope->write_view + (size_t)edit->offset,
                                            edit->size, copy_overwrite, (void *)edit);
            return status == MAPPED_OK ? MAPPED_OK : MAPPED_ERR_WRITE_INCOMPLETE;
        }
    }
#endif
    bool changed = false;
    int status;
    if (edit->kind == ATOMIC_WRITE) {
        status = apply_atomic_edit(scope->handle, edit, initial_size, final_size, atomic_word_size, &changed);
    } else {
        status = apply_regular_edit(scope->handle, edit, initial_size, final_size, &changed);
    }
    scope->changed |= changed;
    if (status != MAPPED_OK) {
        if (changed && status != MAPPED_ERR_FLUSH_FAILED && status != MAPPED_ERR_WRITE_UNCONFIRMED) {
            return MAPPED_ERR_WRITE_INCOMPLETE;
        }
        return status;
    }
    scope->expected_size = final_size;
    return MAPPED_OK;
}

static bool valid_edit(const edit_request *edit)
{
    return edit->offset >= 0 && edit->size <= (uint64_t)INT64_MAX &&
           (edit->kind == INSERT || edit->size <= (uint64_t)(INT64_MAX - edit->offset)) &&
           (edit->kind == ERASE || edit->data || edit->size == 0);
}

// Write session lifetime

static int close_edit(write_session *scope)
{
    // Keep writer admission until the native lock and handle are released.
#if defined(_WIN32)
    const int status = unlock_handle(scope->handle);
#else
    const int status = change_file_lock(scope->handle, F_UNLCK);
#endif
    close_file(scope->handle);
    release_writer(scope->file);
    release_file(scope->file);
    return status;
}

static int open_edit(const char *path, write_session *scope)
{
    file_handle handle;
    file_identity identity;
    int status = open_file(path, true, &handle, &identity);
    if (status != MAPPED_OK) {
        return status;
    }
    file_entry *file;
    status = reserve_file(&identity, NULL, &file);
    if (status != MAPPED_OK) {
        close_file(handle);
        return status;
    }

    admit_writer(file);
#if defined(_WIN32)
    status = lock_handle(handle, true);
#else
    status = change_file_lock(handle, F_WRLCK);
#endif
    if (status != MAPPED_OK) {
        close_file(handle);
        release_writer(file);
        release_file(file);
        return status;
    }
    *scope = (write_session){.file = file, .handle = handle, .path = path};
    if (!file_size(handle, &scope->expected_size) || !path_matches(path, &identity)) {
        (void)close_edit(scope);
        return MAPPED_ERR_IO;
    }
    return MAPPED_OK;
}

static int finish_edit(write_session *scope, bool flush_after_error)
{
    int status = scope->status;
#if defined(_WIN32)
    const int view_status = finish_write_view(scope);
    if (status == MAPPED_OK) {
        status = view_status;
    }
#endif
    if (scope->changed && (status == MAPPED_OK || flush_after_error)) {
        const int flushed = flush_file(scope->handle);
        if (status == MAPPED_OK) {
            status = flushed;
        }
    }
    if (status == MAPPED_OK && scope->changed) {
        int64_t observed;
        if (!file_size(scope->handle, &observed) || observed != scope->expected_size ||
            !path_matches(scope->path, &scope->file->identity)) {
            status = MAPPED_ERR_WRITE_UNCONFIRMED;
        }
    }
    const int cleanup = close_edit(scope);
    if (status == MAPPED_OK && cleanup != MAPPED_OK) {
        status = scope->changed ? MAPPED_ERR_WRITE_UNCONFIRMED : cleanup;
    }
    return status;
}

static int owner_atomic_write(const char *path, int64_t offset, const uint8_t *data, size_t size)
{
    const edit_request edit = {ATOMIC_WRITE, offset, data, size};
    if (!path || !path[0] || !valid_edit(&edit)) {
        return MAPPED_ERR_INVALID_ARGUMENT;
    }
    if (inside_read_scope || active_session) {
        return MAPPED_ERR_REENTRANT;
    }
    if (size == 0) {
        return MAPPED_OK;
    }

    write_session scope;
    const int status = open_edit(path, &scope);
    if (status != MAPPED_OK) {
        return status;
    }
    scope.status = edit_locked(&scope, &edit);
    return finish_edit(&scope, false);
}

static int owner_write_begin(const char *path)
{
    if (!path || !path[0]) {
        return MAPPED_ERR_INVALID_ARGUMENT;
    }
    if (inside_read_scope || active_session) {
        return MAPPED_ERR_REENTRANT;
    }

    const size_t length = strlen(path);
    if (length >= SIZE_MAX - sizeof(write_session)) {
        return MAPPED_ERR_INVALID_ARGUMENT;
    }
    write_session *scope = malloc(sizeof(*scope) + length + 1);
    if (!scope) {
        return MAPPED_ERR_IO;
    }
    char *saved_path = (char *)(scope + 1);
    memcpy(saved_path, path, length + 1);
    const int status = open_edit(saved_path, scope);
    if (status != MAPPED_OK) {
        free(scope);
        return status;
    }
    active_session = scope;
    return MAPPED_OK;
}

static int edit_in_scope(edit_kind kind, int64_t offset, const uint8_t *data, size_t size)
{
    write_session *scope = active_session;
    if (!scope) {
        return MAPPED_ERR_NO_WRITE_SESSION;
    }
    if (scope->status == MAPPED_OK) {
        const edit_request edit = {kind, offset, data, size};
        if (!valid_edit(&edit)) {
            scope->status = MAPPED_ERR_INVALID_ARGUMENT;
        } else if (size != 0) {
            scope->status = edit_locked(scope, &edit);
        }
    }
    return scope->status;
}

static int owner_write(int64_t offset, const uint8_t *data, size_t size)
{
    return edit_in_scope(OVERWRITE, offset, data, size);
}

static int owner_insert(int64_t offset, const uint8_t *data, size_t size)
{
    return edit_in_scope(INSERT, offset, data, size);
}

static int owner_erase(int64_t offset, size_t size)
{
    return edit_in_scope(ERASE, offset, NULL, size);
}

static int owner_write_end(void)
{
    write_session *scope = active_session;
    if (!scope) {
        return MAPPED_ERR_NO_WRITE_SESSION;
    }
    const int status = finish_edit(scope, true);
    active_session = NULL;
    free(scope);
    return status;
}

// Process-wide dispatcher and first-use discovery

typedef struct {
    int (*read_begin)(const char *, mapped_read_scope_state *);
    int (*read_end)(mapped_read_scope_state *);
#if !defined(_WIN32)
    const uint8_t *(*read_arm)(mapped_read_scope_state *);
#endif
    int (*write_begin)(const char *);
    int (*write)(int64_t, const uint8_t *, size_t);
    int (*insert)(int64_t, const uint8_t *, size_t);
    int (*erase)(int64_t, size_t);
    int (*write_end)(void);
    int (*atomic_write)(const char *, int64_t, const uint8_t *, size_t);
} mapped_dispatcher;

// The endpoint name identifies this table layout. Each image has a table,
// but only the image that owns the endpoint serves its table and runs I/O.
static const mapped_dispatcher local_dispatcher = {
    owner_read_begin, owner_read_end,
#if !defined(_WIN32)
    owner_read_arm,
#endif
    owner_write_begin, owner_write, owner_insert, owner_erase,
    owner_write_end, owner_atomic_write
};

#if defined(_WIN32)
enum { dispatcher_pipe_wait_ms = 5000 };
static SRWLOCK discovery_mutex = SRWLOCK_INIT;
static PVOID volatile cached_dispatcher;

static DWORD WINAPI serve_dispatcher(void *context)
{
    const HANDLE pipe = context;
    const DWORD pid = GetCurrentProcessId();
    const mapped_dispatcher *reply = &local_dispatcher;
    const DWORD reply_size = (DWORD)sizeof(reply);
    for (;;) {
        const int wait_failure = TEST_HOOK(TEST_LISTENER_WAIT, NULL, 0);
        const BOOL connected = wait_failure >= 0 && ConnectNamedPipe(pipe, NULL);
        const DWORD error = wait_failure < 0 ? (DWORD)-wait_failure : GetLastError();
        if (!connected && error != ERROR_PIPE_CONNECTED) {
            if (error == ERROR_INVALID_HANDLE) {
                return 0;
            }
            const int reset_failure = TEST_HOOK(TEST_LISTENER_RESET, NULL, 0);
            if (reset_failure < 0 ||
                (!DisconnectNamedPipe(pipe) && GetLastError() != ERROR_PIPE_NOT_CONNECTED)) {
                Sleep(10);
            }
            continue;
        }
        ULONG peer;
        DWORD written;
        if (GetNamedPipeClientProcessId(pipe, &peer) && peer == pid &&
            WriteFile(pipe, &reply, reply_size, &written, NULL) && written == reply_size) {
            // DisconnectNamedPipe discards unread bytes. A joining copy reads
            // immediately, and the pipe cannot wait on a foreign process.
            FlushFileBuffers(pipe);
        }
        DisconnectNamedPipe(pipe);
    }
}

static const mapped_dispatcher *receive_dispatcher_pipe(HANDLE pipe, DWORD pid)
{
    ULONG peer;
    DWORD received;
    const mapped_dispatcher *result = NULL;
    const DWORD reply_size = (DWORD)sizeof(result);
    if (!GetNamedPipeServerProcessId(pipe, &peer) || peer != pid ||
        !ReadFile(pipe, &result, reply_size, &received, NULL) || received != reply_size) {
        return NULL;
    }
    return result;
}

static bool start_dispatcher_pipe(HANDLE pipe)
{
    if (TEST_FAILS(TEST_LISTENER_START, NULL, 0)) {
        return false;
    }
    HMODULE image;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            (const wchar_t *)(const void *)&local_dispatcher, &image)) {
        return false;
    }
    const HANDLE thread = CreateThread(NULL, 0, serve_dispatcher, pipe, 0, NULL);
    if (!thread) {
        return false;
    }
    CloseHandle(thread);
    return true;
}

static const mapped_dispatcher *discover_dispatcher(void)
{
    (void)TEST_HOOK(TEST_DISCOVER, NULL, 0);
    wchar_t name[80];
    const DWORD pid = GetCurrentProcessId();
    if (swprintf(name, sizeof(name) / sizeof(name[0]), L"\\\\.\\pipe\\mapped-file-io-c-v2-%lu",
                 (unsigned long)pid) < 0) {
        return NULL;
    }

    for (;;) {
        HANDLE pipe = CreateFileW(name, GENERIC_READ, 0, NULL, OPEN_EXISTING,
                                  SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
        if (pipe != INVALID_HANDLE_VALUE) {
            const mapped_dispatcher *result = receive_dispatcher_pipe(pipe, pid);
            CloseHandle(pipe);
            return result;
        }

        const DWORD open_error = GetLastError();
        if (open_error == ERROR_PIPE_BUSY) {
            if (!WaitNamedPipeW(name, dispatcher_pipe_wait_ms) && GetLastError() != ERROR_FILE_NOT_FOUND) {
                return NULL;
            }
            continue;
        }
        if (open_error != ERROR_FILE_NOT_FOUND) {
            return NULL;
        }

        pipe = CreateNamedPipeW(name, PIPE_ACCESS_OUTBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1,
                                (DWORD)sizeof(const mapped_dispatcher *), 0, 0, NULL);
        if (pipe == INVALID_HANDLE_VALUE) {
            const DWORD create_error = GetLastError();
            if ((create_error == ERROR_ACCESS_DENIED || create_error == ERROR_PIPE_BUSY) &&
                WaitNamedPipeW(name, dispatcher_pipe_wait_ms)) {
                continue;
            }
            return NULL;
        }

        if (start_dispatcher_pipe(pipe)) {
            return &local_dispatcher;
        }
        CloseHandle(pipe);
        return NULL;
    }
}

static const mapped_dispatcher *get_dispatcher(void)
{
    const mapped_dispatcher *result = InterlockedCompareExchangePointer(&cached_dispatcher, NULL, NULL);
    if (!result) {
        AcquireSRWLockExclusive(&discovery_mutex);
        result = InterlockedCompareExchangePointer(&cached_dispatcher, NULL, NULL);
        if (!result) {
            result = discover_dispatcher();
            InterlockedExchangePointer(&cached_dispatcher, (void *)result);
        }
        ReleaseSRWLockExclusive(&discovery_mutex);
    }
    return result;
}
#else
enum { dispatcher_start_attempts = 5000 };
static pthread_mutex_t discovery_mutex = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(const mapped_dispatcher *) cached_dispatcher;

#if defined(__APPLE__)
static char dispatcher_socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static void unlink_dispatcher_socket(void)
{
    if (dispatcher_socket_path[0]) {
        unlink(dispatcher_socket_path);
    }
}
#endif

static socklen_t dispatcher_address(struct sockaddr_un *address)
{
    address->sun_family = AF_UNIX;
#if defined(__APPLE__)
    char temporary[sizeof(address->sun_path)];
    const size_t length = confstr(_CS_DARWIN_USER_TEMP_DIR, temporary, sizeof(temporary));
    int query[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc process;
    size_t size = sizeof(process);
    if (length == 0 || length >= sizeof(temporary) ||
        sysctl(query, sizeof(query) / sizeof(query[0]), &process, &size, NULL, 0) != 0 ||
        size != sizeof(process)) {
        return 0;
    }
    const int written = snprintf(address->sun_path, sizeof(address->sun_path), "%smfio-v2-%x-%llx-%lx",
                                 temporary, (unsigned)getpid(),
                                 (unsigned long long)process.kp_proc.p_starttime.tv_sec,
                                 (unsigned long)process.kp_proc.p_starttime.tv_usec);
    if (written < 0 || (size_t)written >= sizeof(address->sun_path)) {
        return 0;
    }
    const socklen_t used = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)written + 1);
    address->sun_len = (unsigned char)used;
    return used;
#else
    const int written = snprintf(address->sun_path + 1, sizeof(address->sun_path) - 1,
                                 "mapped-file-io-c-v2-%ld", (long)getpid());
    if (written < 0 || (size_t)written >= sizeof(address->sun_path) - 1) {
        return 0;
    }
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)written);
#endif
}

static bool dispatcher_peer_is_local(int connection)
{
#if defined(__APPLE__)
    pid_t peer;
    socklen_t size = sizeof(peer);
    return getsockopt(connection, SOL_LOCAL, LOCAL_PEERPID, &peer, &size) == 0 && peer == getpid();
#else
    struct ucred peer;
    socklen_t size = sizeof(peer);
    return getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.pid == getpid();
#endif
}

static bool pin_dispatcher_image(void)
{
    Dl_info image;
    if (!dladdr(&local_dispatcher, &image) || !image.dli_fname) {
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
    return dlopen(image.dli_fname, RTLD_NOW | RTLD_NOLOAD) != NULL;
}

static void *serve_dispatcher(void *context)
{
    const int listener = (int)(intptr_t)context;
    const mapped_dispatcher *reply = &local_dispatcher;
    for (;;) {
        const int wait_failure = TEST_HOOK(TEST_LISTENER_WAIT, NULL, 0);
#if defined(__APPLE__)
        const int connection = wait_failure < 0 ? -1 : accept(listener, NULL, NULL);
#else
        const int connection = wait_failure < 0 ? -1 : accept4(listener, NULL, NULL, SOCK_CLOEXEC);
#endif
        if (connection < 0) {
            const int error = wait_failure < 0 ? -wait_failure : errno;
            if (error == EINTR || error == ECONNABORTED) {
                continue;
            }
            if (error == EBADF || error == ENOTSOCK || error == EINVAL) {
                return NULL;
            }
            // A failed accept must not strand the still-bound endpoint.
            const struct timespec delay = {.tv_nsec = 10000000};
            nanosleep(&delay, NULL);
            continue;
        }

#if defined(__APPLE__)
        const int enabled = 1;
        if (fcntl(connection, F_SETFD, FD_CLOEXEC) != 0 ||
            setsockopt(connection, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0) {
            close(connection);
            continue;
        }
        const int flags = 0;
#else
        const int flags = MSG_NOSIGNAL;
#endif
        if (dispatcher_peer_is_local(connection)) {
            size_t sent = 0;
            while (sent < sizeof(reply)) {
                const ssize_t count = send(connection, (const char *)&reply + sent,
                                           sizeof(reply) - sent, flags);
                if (count < 0 && errno == EINTR) {
                    continue;
                }
                if (count <= 0) {
                    break;
                }
                sent += (size_t)count;
            }
#if defined(__APPLE__)
            if (sent == sizeof(reply)) {
                (void)TEST_HOOK(TEST_DISPATCHER_SENT, NULL, 0);
                // LOCAL_PEERPID requires a connected peer. Keep the socket open
                // until the joining copy has checked the peer and read the reply.
                struct pollfd peer = {.fd = connection, .events = POLLIN};
                (void)poll(&peer, 1, 5000);
            }
#endif
        }
        close(connection);
    }
}

static int dispatcher_socket(void)
{
#if defined(__APPLE__)
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        close(fd);
        return -1;
    }
    return fd;
#else
    return socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#endif
}

static bool start_dispatcher_listener(int listener)
{
    if (TEST_FAILS(TEST_LISTENER_START, NULL, 0)) {
        return false;
    }
    if (!pin_dispatcher_image() || listen(listener, SOMAXCONN) != 0) {
        return false;
    }
    // Take the listener out of the host's process-directed signal delivery.
    sigset_t mask, previous;
    if (sigfillset(&mask) != 0 || pthread_sigmask(SIG_BLOCK, &mask, &previous) != 0) {
        return false;
    }
    pthread_t thread;
    const int status = pthread_create(&thread, NULL, serve_dispatcher, (void *)(intptr_t)listener);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (status != 0) {
        return false;
    }
    pthread_detach(thread);
    return true;
}

static const mapped_dispatcher *receive_dispatcher(int connection)
{
    const mapped_dispatcher *result = NULL;
#if defined(__APPLE__)
    (void)TEST_HOOK(TEST_DISPATCHER_CONNECTED, NULL, 0);
    const struct timeval timeout = {.tv_sec = 5};
    if (setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
        return NULL;
    }
#else
    if (!dispatcher_peer_is_local(connection)) {
        return NULL;
    }
#endif
    size_t received = 0;
    while (received < sizeof(result)) {
        const ssize_t count = recv(connection, (char *)&result + received, sizeof(result) - received, 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return NULL;
        }
        received += (size_t)count;
    }
#if defined(__APPLE__)
    // connect can complete before accept establishes the server's peer PID.
    // Read the reply first and authenticate the peer before using the pointer.
    (void)TEST_HOOK(TEST_BEFORE_PEER_CHECK, NULL, 0);
    if (!dispatcher_peer_is_local(connection)) {
        return NULL;
    }
#endif
    return result;
}

static const mapped_dispatcher *discover_dispatcher(void)
{
    (void)TEST_HOOK(TEST_DISCOVER, NULL, 0);
    struct sockaddr_un address = {0};
    const socklen_t length = dispatcher_address(&address);
    if (length == 0) {
        return NULL;
    }

    // bind elects one owner. Retry only during the interval between bind and
    // listen, when the address exists but connections are still refused.
    for (unsigned attempt = 0; attempt < dispatcher_start_attempts; ++attempt) {
        const int connection = dispatcher_socket();
        if (connection < 0) {
            return NULL;
        }
        if (connect(connection, (const struct sockaddr *)&address, length) == 0) {
            const mapped_dispatcher *result = receive_dispatcher(connection);
            close(connection);
            return result;
        }
        const int connect_error = errno;
        close(connection);
        if (connect_error == EINTR || connect_error == EAGAIN) {
            continue;
        }
        if (connect_error != ENOENT && connect_error != ECONNREFUSED) {
            return NULL;
        }

        const int listener = dispatcher_socket();
        if (listener < 0) {
            return NULL;
        }
#if defined(__APPLE__)
        const int bind_failure = TEST_HOOK(TEST_DISPATCHER_BIND, NULL, 0);
        const int bound = bind_failure < 0 ? -1 : bind(listener, (const struct sockaddr *)&address, length);
#else
        const int bound = bind(listener, (const struct sockaddr *)&address, length);
#endif
        if (bound != 0) {
#if defined(__APPLE__)
            const int bind_error = bind_failure < 0 ? -bind_failure : errno;
            // Two binds can race after lookup and before the socket node is created.
            const bool already_bound = bind_error == EADDRINUSE || bind_error == EEXIST;
#else
            const bool already_bound = errno == EADDRINUSE;
#endif
            close(listener);
            if (!already_bound) {
                return NULL;
            }
            const struct timespec delay = {.tv_nsec = 1000000};
            nanosleep(&delay, NULL);
            continue;
        }

        if (start_dispatcher_listener(listener)) {
#if defined(__APPLE__)
            memcpy(dispatcher_socket_path, address.sun_path, sizeof(dispatcher_socket_path));
            atexit(unlink_dispatcher_socket);
#endif
            return &local_dispatcher;
        }
        close(listener);
#if defined(__APPLE__)
        unlink(address.sun_path);
#endif
        return NULL;
    }
    return NULL;
}

static const mapped_dispatcher *get_dispatcher(void)
{
    const mapped_dispatcher *result = atomic_load_explicit(&cached_dispatcher, memory_order_acquire);
    if (!result) {
        pthread_mutex_lock(&discovery_mutex);
        result = atomic_load_explicit(&cached_dispatcher, memory_order_relaxed);
        if (!result) {
            result = discover_dispatcher();
            atomic_store_explicit(&cached_dispatcher, result, memory_order_release);
        }
        pthread_mutex_unlock(&discovery_mutex);
    }
    return result;
}
#endif

// Public API

mapped_read_scope_state *mapped_read_scope_enter(const char *path, mapped_status *status,
                                                mapped_read_scope_state *scope)
{
    const mapped_dispatcher *dispatcher = get_dispatcher();
    const int result = dispatcher ? dispatcher->read_begin(path, scope) : MAPPED_ERR_IO;
    if (result != MAPPED_OK) {
        *status = (mapped_status)result;
        return NULL;
    }
    scope->output = status;
#if defined(_WIN32)
    scope->result = MAPPED_OK;
#else
    // A fault skips the loop increment that records normal completion.
    scope->result = MAPPED_ERR_MAPPING_FAULT;
#endif
    return scope;
}

void mapped_read_scope_leave(mapped_read_scope_state *scope)
{
    *scope->output = (mapped_status)get_dispatcher()->read_end(scope);
}

#if !defined(_WIN32)
const uint8_t *mapped_read_scope_arm(mapped_read_scope_state *scope)
{
    return get_dispatcher()->read_arm(scope);
}
#endif

int mapped_write_begin(const char *path)
{
    const mapped_dispatcher *dispatcher = get_dispatcher();
    return dispatcher ? dispatcher->write_begin(path) : MAPPED_ERR_IO;
}

int mapped_write(int64_t offset, const uint8_t *data, size_t size)
{
    const mapped_dispatcher *dispatcher = get_dispatcher();
    return dispatcher ? dispatcher->write(offset, data, size) : MAPPED_ERR_IO;
}

int mapped_insert(int64_t offset, const uint8_t *data, size_t size)
{
    const mapped_dispatcher *dispatcher = get_dispatcher();
    return dispatcher ? dispatcher->insert(offset, data, size) : MAPPED_ERR_IO;
}

int mapped_erase(int64_t offset, size_t size)
{
    const mapped_dispatcher *dispatcher = get_dispatcher();
    return dispatcher ? dispatcher->erase(offset, size) : MAPPED_ERR_IO;
}

int mapped_write_end(void)
{
    const mapped_dispatcher *dispatcher = get_dispatcher();
    return dispatcher ? dispatcher->write_end() : MAPPED_ERR_IO;
}

int mapped_atomic_write(const char *path, int64_t offset, const uint8_t *data, size_t size)
{
    const mapped_dispatcher *dispatcher = get_dispatcher();
    return dispatcher ? dispatcher->atomic_write(path, offset, data, size) : MAPPED_ERR_IO;
}
