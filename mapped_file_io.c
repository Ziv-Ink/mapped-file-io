// Shared pool, admission and edit policy.
#if defined(__linux__)
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0602
#endif

#include "mapped_file_io.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t id[3];
    size_t size;
    int64_t seconds;
    uint32_t fraction;
} metadata;

typedef struct binding {
    struct binding *next;
    uint64_t generation;
    char path[];
} binding;

typedef struct wait_queue wait_queue;

typedef struct entry {
    struct entry *next;
    metadata baseline;
    intptr_t file;
    uint8_t *bytes;
    binding *paths;
    wait_queue *waiters;
    size_t readers;
    uint64_t used;
    bool writer, writable, retired, cached;
} entry;

static entry *directory;
static uint64_t sequence;
static thread_local struct {
    entry *file;
    char *path;
    void *payload;
    uint64_t generation;
    uint32_t edit_error;
    mapped_file_status failure;
    bool write, dirty, fault, atomic_store_attempted;
} active;

// Native operations return zero on success or a saved native error.
enum access_mode { attributes, readable, writable };
static uint32_t path_key(const char *, char **);
static uint32_t open_native(const char *, enum access_mode, intptr_t *, metadata *);
static uint32_t inspect_path(const char *, metadata *);
static void close_native(intptr_t);
static uint32_t map_native(entry *);
static uint32_t unmap_native(entry *);
static uint32_t resize_native(entry *, size_t);
static uint32_t flush_native(entry *);
static void publish_range(const entry *);
static void atomic_native(entry *, size_t, unsigned, const void *, size_t);
static bool atomic_supported(unsigned);
static uint32_t memory_error(void);
static void restore_error(uint32_t);
static void lock_directory(void);
static void unlock_directory(void);
static uint32_t wait_file(wait_queue **slot);
static void wake_file(wait_queue *queue);
static void release_queue(wait_queue *queue);
static void disarm_native(void);

#ifdef MAPPED_FILE_TEST_FLUSH_ERROR
// Only the fault-injection test executable supplies these hooks.
extern uint32_t mapped_file_test_flush_error(void);
extern void mapped_file_test_after_flush(void);
extern uint32_t mapped_file_test_resize_error(void);
extern uint32_t mapped_file_test_remap_error(void);
#endif

static bool same_identity(const metadata *a, const metadata *b)
{
    return memcmp(a->id, b->id, sizeof a->id) == 0;
}

static bool same_time(const metadata *a, const metadata *b)
{
    return a->seconds == b->seconds && a->fraction == b->fraction;
}

static entry *identity_entry(const metadata *info)
{
    for (entry *e = directory; e; e = e->next)
        if (same_identity(&e->baseline, info)) return e;
    return nullptr;
}

static binding **path_link(entry *e, const char *path)
{
    binding **p = &e->paths;
    while (*p && strcmp((*p)->path, path) != 0) p = &(*p)->next;
    return p;
}

static entry *path_entry(const char *path)
{
    for (entry *e = directory; e; e = e->next)
        if (!e->retired && *path_link(e, path)) return e;
    return nullptr;
}

static bool bind_path(entry *e, const char *path)
{
    binding **p = path_link(e, path);
    if (!*p) {
        size_t size = strlen(path) + 1;
        binding *b = malloc(sizeof(*b) + size);
        if (!b) return false;
        memcpy(b->path, path, size);
        b->generation = ++sequence;
        b->next = nullptr;
        *p = b;
    }
    active.generation = (*p)->generation;
    return true;
}

static void forget_path(entry *e)
{
    binding **p = path_link(e, active.path);
    if (*p && (*p)->generation == active.generation) {
        binding *old = *p;
        *p = old->next;
        free(old);
    }
}

// Keep a tombstone in the directory during native teardown. An alias opening
// concurrently waits for teardown before publishing another view of this ID.
static void dispose_locked(entry *e)
{
    e->writer = e->retired = true;
    e->cached = false;
    unlock_directory();
    unmap_native(e);
    close_native(e->file);
    lock_directory();
    entry **link = &directory;
    while (*link != e) link = &(*link)->next;
    *link = e->next;
    while (e->paths) {
        binding *old = e->paths;
        e->paths = old->next;
        free(old);
    }
    wake_file(e->waiters);
    release_queue(e->waiters);
    free(e);
}

static void cache_locked(entry *e)
{
    if (e->cached || !e->baseline.size) return;
    size_t count = 0;
    entry *victim = nullptr;
    for (entry *it = directory; it; it = it->next) {
        if (!it->cached) continue;
        ++count;
        if (!it->readers && !it->writer && (!victim || it->used < victim->used)) victim = it;
    }
    if (count < 32 || victim) {
        e->cached = true;
        if (count >= 32) dispose_locked(victim);
    }
}

static mapped_file_status validate(entry *e, const metadata *now, bool time, bool *stale)
{
    if (!same_identity(now, &e->baseline)) return MAPPED_FILE_CHANGED;
    if (now->size != e->baseline.size || (time && !same_time(now, &e->baseline))) {
        *stale = true;
        return MAPPED_FILE_CHANGED;
    }
    return MAPPED_FILE_OK;
}

// Protected by the directory mutex. A queued writer's identity survives
// entry retirement and path re-resolution until admission or failure.
typedef struct waiting_writer {
    struct waiting_writer *next;
    uint64_t id[3];
    wait_queue *readers;
} waiting_writer;
static waiting_writer *waiting_writers;

static waiting_writer *writer_for(const uint64_t *id)
{
    for (waiting_writer *w = waiting_writers; w; w = w->next)
        if (memcmp(w->id, id, sizeof w->id) == 0) return w;
    return nullptr;
}

static mapped_file_status owner_begin(const char *path, bool write,
                                      const uint8_t **bytes, size_t *length, uint32_t *error)
{
    if (active.file) return MAPPED_FILE_NESTED;
    if (!path || !*path) return MAPPED_FILE_INVALID_ARGUMENT;
    *error = path_key(path, &active.path);
    if (*error) return MAPPED_FILE_IO_ERROR;
    intptr_t opened = -1;
    metadata info = {};
    entry *e;
    bool create = false, waited = false;
    waiting_writer pending = {};
    mapped_file_status status = MAPPED_FILE_OK;
    lock_directory();
    for (;;) {
        e = path_entry(active.path);
        if (!e && opened == -1) {
            unlock_directory();
            *error = open_native(active.path, write ? writable : readable, &opened, &info);
            lock_directory();
            if (*error) break;
            continue;
        }
        if (!e) e = identity_entry(&info);
        const uint64_t *id = e ? e->baseline.id : info.id;
        if (waited && memcmp(pending.id, id, sizeof pending.id) != 0) {
            status = MAPPED_FILE_CHANGED;
            break;
        }
        waiting_writer *ahead = write ? nullptr : writer_for(id);
        if (ahead || (e && (e->writer || e->retired || (write && e->readers)))) {
            // Re-resolve after waking. Never retain an entry pointer over a wait.
            if (write && !waited) {
                memcpy(pending.id, id, sizeof pending.id);
                pending.next = waiting_writers;
                waiting_writers = &pending;
                waited = true;
            }
            *error = wait_file(ahead ? &ahead->readers : &e->waiters);
            if (*error) break;
            if (opened != -1) {
                unlock_directory();
                close_native(opened);
                opened = -1;
                lock_directory();
            }
            continue;
        }
        if (!e) {
            e = calloc(1, sizeof *e);
            if (!e) { *error = memory_error(); break; }
            e->file = opened;
            opened = -1;
            e->writable = write;
            e->baseline = info;
            e->next = directory;
            directory = e;
            create = true;
        }
        if (!bind_path(e, active.path)) {
            *error = memory_error();
            if (create) dispose_locked(e);
            break;
        }
        e->writer = create || write;
        if (!write) ++e->readers;
        e->used = ++sequence;
        active.file = e;
        active.write = write;
        break;
    }
    if (waited) {
        waiting_writer **link = &waiting_writers;
        while (*link != &pending) link = &(*link)->next;
        *link = pending.next;
        wake_file(pending.readers);
        release_queue(pending.readers);
    }
    unlock_directory();
    if (opened != -1) close_native(opened);
    if (*error || status != MAPPED_FILE_OK) {
        free(active.path);
        active.path = nullptr;
        return *error ? MAPPED_FILE_IO_ERROR : status;
    }

    bool stale = false;
    if (write && !e->writable) {
        intptr_t upgrade;
        *error = open_native(active.path, writable, &upgrade, &info);
        if (!*error) {
            status = validate(e, &info, true, &stale);
            if (status == MAPPED_FILE_OK) {
                *error = unmap_native(e);
                if (!*error) {
                    close_native(e->file);
                    e->file = upgrade;
                    e->writable = true;
                    upgrade = -1;
                    *error = map_native(e);
                }
                stale = *error != 0;
            }
            if (upgrade != -1) close_native(upgrade);
        }
    } else if (write) {
        *error = inspect_path(active.path, &info);
        if (!*error) status = validate(e, &info, true, &stale);
    }
    if (create && !*error && status == MAPPED_FILE_OK) {
        *error = map_native(e);
        stale = *error != 0;
    }

    lock_directory();
    if (*error || status != MAPPED_FILE_OK) {
        forget_path(e);
        e->retired |= stale || create;
        if (!write) --e->readers;
        e->writer = false;
        if (!e->readers && (e->retired || !e->cached)) dispose_locked(e);
        else wake_file(e->waiters);
    } else {
        cache_locked(e);
        if (create && !write) { e->writer = false; wake_file(e->waiters); }
        *bytes = e->bytes;
        *length = e->baseline.size;
    }
    unlock_directory();
    if (*error || status != MAPPED_FILE_OK) {
        free(active.path);
        memset(&active, 0, sizeof active);
        return *error ? MAPPED_FILE_IO_ERROR : status;
    }
    return MAPPED_FILE_OK;
}

static mapped_file_status owner_end(mapped_file_status status, uint32_t *error)
{
    entry *e = active.file;
    disarm_native();
    metadata now = {};
    bool stale = active.fault || active.edit_error;
    bool forget = false;
    if (status == MAPPED_FILE_OK && !active.fault) {
        if (active.dirty) {
#ifdef MAPPED_FILE_TEST_FLUSH_ERROR
            *error = mapped_file_test_flush_error();
            if (!*error)
#endif
                *error = flush_native(e);
#ifdef MAPPED_FILE_TEST_FLUSH_ERROR
            if (!*error) mapped_file_test_after_flush();
#endif
        }
        if (*error) stale = true;
        else {
            *error = inspect_path(active.path, &now);
            if (!*error) status = validate(e, &now, !active.dirty, &stale);
            forget = *error || status == MAPPED_FILE_CHANGED;
        }
        if (*error) status = MAPPED_FILE_IO_ERROR;
    }
    lock_directory();
    if (forget) forget_path(e);
    e->retired |= stale;
    if (active.write) {
        if (active.dirty && !e->retired && status == MAPPED_FILE_OK) {
            e->baseline.seconds = now.seconds;
            e->baseline.fraction = now.fraction;
            cache_locked(e);
        }
        e->writer = false;
    } else --e->readers;
    if (!e->writer && !e->readers && (e->retired || !e->cached || !e->baseline.size))
        dispose_locked(e);
    else if (!e->readers) wake_file(e->waiters);
    unlock_directory();
    if (active.failure && !active.fault) {
        status = active.failure;
        *error = active.edit_error;
    }
    if (active.atomic_store_attempted && (status != MAPPED_FILE_OK || active.fault))
        status = MAPPED_FILE_WRITE_UNCONFIRMED;
    free(active.payload);
    free(active.path);
    memset(&active, 0, sizeof active);
    return status;
}

// A mapped load can fault while preparing the word. Keep the marker between
// those reads and the single native store, including across signal recovery.
static inline void mark_atomic_store(void)
{
    atomic_signal_fence(memory_order_seq_cst);
    active.atomic_store_attempted = true;
    atomic_signal_fence(memory_order_seq_cst);
}

enum edit_kind { overwrite, insert, erase, atomic_patch };

static mapped_file_status owner_edit(enum edit_kind kind, uint64_t offset,
                                     const void *source, size_t count)
{
    if (!active.write) return MAPPED_FILE_UNAVAILABLE;
    if (active.failure) {
        if (active.edit_error) restore_error(active.edit_error);
        return active.failure;
    }
    entry *e = active.file;
    size_t size = e->baseline.size;
    if (offset > size || (kind != insert && count > size - offset) ||
        (kind != erase && count && !source) ||
        (kind == insert && count > (size_t)PTRDIFF_MAX - size))
        return active.failure = MAPPED_FILE_INVALID_ARGUMENT;
    if (!count) return MAPPED_FILE_OK;
    size_t at = (size_t)offset;
    if (kind == atomic_patch) {
        bool fits = false;
        for (unsigned width = 4; width <= 8; width *= 2) {
            size_t start = at - at % width;
            if (width > size - start || count > width - at % width) continue;
            fits = true;
            if (!atomic_supported(width)) continue;
            active.dirty = true;
            atomic_native(e, at, width, source, count);
            return MAPPED_FILE_OK;
        }
        return active.failure = fits ? MAPPED_FILE_UNSUPPORTED : MAPPED_FILE_INVALID_ARGUMENT;
    }
    if (kind == overwrite) {
        active.dirty = true;
        memmove(e->bytes + at, source, count);
        return MAPPED_FILE_OK;
    }
    size_t next_size;
    if (kind == insert) {
        active.payload = malloc(count);
        if (!active.payload) { active.edit_error = memory_error(); goto failed; }
        memcpy(active.payload, source, count);
        next_size = size + count;
    } else {
        if (size - at > count) {
            active.dirty = true;
            memmove(e->bytes + at, e->bytes + at + count, size - at - count);
        }
        next_size = size - count;
    }
    publish_range(nullptr);
    active.edit_error = unmap_native(e);
#ifdef MAPPED_FILE_TEST_FLUSH_ERROR
    if (!active.edit_error) active.edit_error = mapped_file_test_resize_error();
#endif
    if (!active.edit_error) active.edit_error = resize_native(e, next_size);
    if (!active.edit_error) {
        active.dirty = true;
        e->baseline.size = next_size;
#ifdef MAPPED_FILE_TEST_FLUSH_ERROR
        active.edit_error = mapped_file_test_remap_error();
        if (!active.edit_error)
#endif
            active.edit_error = map_native(e);
    }
    if (active.edit_error) goto failed;
    publish_range(e);
    if (kind == insert) {
        memmove(e->bytes + at + count, e->bytes + at, size - at);
        memcpy(e->bytes + at, active.payload, count);
        free(active.payload);
        active.payload = nullptr;
    }
    return MAPPED_FILE_OK;
failed:
    restore_error(active.edit_error);
    return active.failure = MAPPED_FILE_IO_ERROR;
}

// Versioned private C ABI. A copy exposes only local forwarding functions;
// allocation, admission, TLS and finalization all run inside the elected owner.
typedef struct {
    uint32_t version, size;
    mapped_file_status (*begin)(const char *, bool, const uint8_t **, size_t *, uint32_t *);
    mapped_file_status (*end)(mapped_file_status, uint32_t *);
    mapped_file_status (*edit)(enum edit_kind, uint64_t, const void *, size_t);
    bool (*arm)(void *);
    mapped_file_status (*recover)(void);
    int (*filter)(const void *);
    bool (*nested)(void);
    bool (*can_retry)(void);
} mapped_dispatcher;
static const mapped_dispatcher *get_dispatcher(void);
static bool owner_can_retry(void) { return active.fault && !active.dirty && !active.failure; }
static bool owner_nested(void) { return active.file != nullptr; }
static bool owner_arm(void *);
static mapped_file_status owner_recover(void);
static int owner_filter(const void *);
#ifndef MAPPED_FILE_TEST_ABI_VERSION
enum { dispatcher_version = 1 };
#else
enum { dispatcher_version = MAPPED_FILE_TEST_ABI_VERSION };
#endif
static const mapped_dispatcher local_dispatcher = {
    dispatcher_version, sizeof(mapped_dispatcher), owner_begin, owner_end, owner_edit,
    owner_arm, owner_recover, owner_filter, owner_nested, owner_can_retry
};

static const mapped_dispatcher *compatible(const mapped_dispatcher *d)
{
    return d && d->version == dispatcher_version && d->size >= offsetof(mapped_dispatcher, can_retry) && d->begin && d->end &&
        d->edit && d->arm && d->recover && d->filter && d->nested ? d : nullptr;
}

mapped_file_detail_lease mapped_file_detail_begin(const char *path, bool write,
                                                 mapped_file_status *result)
{
    const mapped_dispatcher *d = get_dispatcher();
    mapped_file_detail_lease lease = {.result = result};
    uint32_t error = 0;
    *result = d ? d->begin(path, write, &lease.bytes, &lease.length, &error) : MAPPED_FILE_UNAVAILABLE;
    if (*result == MAPPED_FILE_OK) lease.owner = d;
    if (error) restore_error(error);
    return lease;
}

bool mapped_file_detail_can_retry(const mapped_file_detail_lease *lease)
{
    const mapped_dispatcher *d = lease->owner;
    return d->size >= sizeof(*d) && d->can_retry && d->can_retry();
}

void mapped_file_detail_end(mapped_file_detail_lease *lease)
{
    const mapped_dispatcher *d = lease->owner;
    if (!d) return;
    uint32_t error = 0;
    *lease->result = d->end(*lease->result, &error);
    if (error) restore_error(error);
}

static mapped_file_status edit_call(enum edit_kind kind, size_t at, const void *src, size_t n)
{
    const mapped_dispatcher *d = get_dispatcher();
    return d ? d->edit(kind, at, src, n) : MAPPED_FILE_UNAVAILABLE;
}

mapped_file_status mapped_file_overwrite(size_t at, const void *src, size_t n)
{
    return edit_call(overwrite, at, src, n);
}

mapped_file_status mapped_file_insert(size_t at, const void *src, size_t n)
{
    return edit_call(insert, at, src, n);
}

mapped_file_status mapped_file_erase(size_t at, size_t n)
{
    return edit_call(erase, at, nullptr, n);
}

mapped_file_status mapped_file_atomic_overwrite(const char *path, uint64_t at,
                                               const void *src, size_t n)
{
    const mapped_dispatcher *d = get_dispatcher();
    if (!d) return MAPPED_FILE_UNAVAILABLE;
    if (d->nested()) return MAPPED_FILE_NESTED;
    if (!n) return MAPPED_FILE_OK;
    if (!src || n > 8) return MAPPED_FILE_INVALID_ARGUMENT;
    MAPPED_FILE_WRITE(path, result) {
        d->edit(atomic_patch, at, src, n);
    } MAPPED_FILE_END();
    return result;
}

#if defined(_WIN32)
// Windows: native files, SEH and process owner discovery.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>

static SRWLOCK pool_mutex = SRWLOCK_INIT;
struct wait_queue {
    size_t refs;
    CONDITION_VARIABLE condition;
};
static void lock_directory(void) { AcquireSRWLockExclusive(&pool_mutex); }
static void unlock_directory(void) { ReleaseSRWLockExclusive(&pool_mutex); }
static void release_queue(wait_queue *queue)
{
    if (queue && --queue->refs == 0) free(queue);
}

static uint32_t wait_file(wait_queue **slot)
{
    wait_queue *queue = *slot;
    if (!queue) {
        queue = malloc(sizeof *queue);
        if (!queue) return ERROR_OUTOFMEMORY;
        InitializeConditionVariable(&queue->condition);
        queue->refs = 1;
        *slot = queue;
    }
    // The directory entry can be evicted before this thread reacquires
    // the mutex. Hold the condition itself alive across the wait.
    ++queue->refs;
    DWORD error = SleepConditionVariableSRW(&queue->condition, &pool_mutex, INFINITE, 0)
        ? 0 : GetLastError();
    release_queue(queue);
    return error;
}

static void wake_file(wait_queue *queue)
{
    if (queue) WakeAllConditionVariable(&queue->condition);
}

static uint32_t memory_error(void) { return ERROR_OUTOFMEMORY; }
static void restore_error(uint32_t error) { SetLastError(error); }
static void close_native(intptr_t file) { CloseHandle((HANDLE)file); }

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

static uint32_t open_native(const char *path, enum access_mode mode, intptr_t *file, metadata *out)
{
    wchar_t *wide;
    DWORD error = wide_path(path, &wide);
    if (error) return error;
    DWORD access = mode == attributes ? FILE_READ_ATTRIBUTES : GENERIC_READ;
    if (mode == writable) access |= GENERIC_WRITE;
    HANDLE h = CreateFileW(wide, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) error = GetLastError();
    free(wide);
    if (error) return error;
    FILE_ID_INFO id;
    BY_HANDLE_FILE_INFORMATION st;
    if (!GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof id) ||
        !GetFileInformationByHandle(h, &st)) error = GetLastError();
    else if ((st.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || GetFileType(h) != FILE_TYPE_DISK)
        error = ERROR_INVALID_DATA;
    else {
        uint64_t size = (uint64_t)st.nFileSizeHigh << 32 | st.nFileSizeLow;
        if (size > PTRDIFF_MAX) error = ERROR_FILE_TOO_LARGE;
        else {
            *out = (metadata){.size = (size_t)size, .seconds = st.ftLastWriteTime.dwHighDateTime,
                              .fraction = st.ftLastWriteTime.dwLowDateTime};
            out->id[0] = id.VolumeSerialNumber;
            memcpy(out->id + 1, id.FileId.Identifier, sizeof id.FileId.Identifier);
            *file = (intptr_t)h;
            return 0;
        }
    }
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

static uint32_t map_native(entry *e)
{
    if (!e->baseline.size) return 0;
    HANDLE section = CreateFileMappingW((HANDLE)e->file, nullptr, e->writable ? PAGE_READWRITE : PAGE_READONLY,
                                        0, 0, nullptr);
    if (!section) return GetLastError();
    e->bytes = MapViewOfFile(section, e->writable ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, e->baseline.size);
    DWORD error = e->bytes ? 0 : GetLastError();
    CloseHandle(section); // The view keeps the section alive until unmap.
    return error;
}

static uint32_t unmap_native(entry *e)
{
    if (e->bytes && !UnmapViewOfFile(e->bytes)) return GetLastError();
    e->bytes = nullptr;
    return 0;
}

static uint32_t resize_native(entry *e, size_t size)
{
    FILE_END_OF_FILE_INFO extent = {};
    extent.EndOfFile.QuadPart = (LONGLONG)size;
    return SetFileInformationByHandle((HANDLE)e->file, FileEndOfFileInfo, &extent, sizeof extent)
        ? 0 : GetLastError();
}

static uint32_t flush_native(entry *e)
{
    if (e->bytes && !FlushViewOfFile(e->bytes, e->baseline.size)) return GetLastError();
    FILETIME time;
    GetSystemTimeAsFileTime(&time);
    if (!SetFileTime((HANDLE)e->file, nullptr, nullptr, &time) || !FlushFileBuffers((HANDLE)e->file))
        return GetLastError();
    return 0;
}

static bool atomic_supported(unsigned width) { return width == 4 || sizeof(void *) == 8; }
static void atomic_native(entry *e, size_t at, unsigned width, const void *src, size_t n)
{
    uint8_t *p = e->bytes + at - at % width;
    if (width == 4) {
        LONG word;
        memcpy(&word, p, sizeof word);
        memcpy((uint8_t *)&word + at % width, src, n);
        mark_atomic_store();
        InterlockedExchange((volatile LONG *)p, word);
    } else {
        LONG64 word;
        memcpy(&word, p, sizeof word);
        memcpy((uint8_t *)&word + at % width, src, n);
        mark_atomic_store();
        InterlockedExchange64((volatile LONG64 *)p, word);
    }
}

static void publish_range(const entry *e) { (void)e; }
static void disarm_native(void) {}
static bool owner_arm(void *unused) { (void)unused; return true; }
static mapped_file_status owner_recover(void) { return MAPPED_FILE_FAULT; }

static int owner_filter(const void *exception)
{
    const EXCEPTION_RECORD *record = ((const EXCEPTION_POINTERS *)exception)->ExceptionRecord;
    const entry *e = active.file;
    if (record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR && record->NumberParameters >= 2 &&
        e && e->bytes && record->ExceptionInformation[1] - (uintptr_t)e->bytes < e->baseline.size) {
        active.fault = true;
        return EXCEPTION_EXECUTE_HANDLER;
    }
    // An unrelated unwind may interrupt a write halfway through an edit.
    if (active.write) active.fault = true;
    return EXCEPTION_CONTINUE_SEARCH;
}

int mapped_file_detail_filter(const mapped_file_detail_lease *lease, const void *exception)
{
    const mapped_dispatcher *d = lease->owner;
    return d->filter(exception);
}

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
        const BOOL connected = ConnectNamedPipe(pipe, nullptr);
        const DWORD error = GetLastError();
        if (!connected && error != ERROR_PIPE_CONNECTED) {
            if (error == ERROR_INVALID_HANDLE) {
                return 0;
            }
            if (!DisconnectNamedPipe(pipe) && GetLastError() != ERROR_PIPE_NOT_CONNECTED) {
                Sleep(10);
            }
            continue;
        }
        ULONG peer;
        DWORD written;
        if (GetNamedPipeClientProcessId(pipe, &peer) && peer == pid &&
            WriteFile(pipe, &reply, reply_size, &written, nullptr) && written == reply_size) {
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
    const mapped_dispatcher *result = nullptr;
    const DWORD reply_size = (DWORD)sizeof(result);
    if (!GetNamedPipeServerProcessId(pipe, &peer) || peer != pid ||
        !ReadFile(pipe, &result, reply_size, &received, nullptr) || received != reply_size) {
        return nullptr;
    }
    return result;
}

static bool start_dispatcher_pipe(HANDLE pipe)
{
    HMODULE image;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            (const wchar_t *)(const void *)&local_dispatcher, &image)) {
        return false;
    }
    const HANDLE thread = CreateThread(nullptr, 0, serve_dispatcher, pipe, 0, nullptr);
    if (!thread) {
        return false;
    }
    CloseHandle(thread);
    return true;
}

static const mapped_dispatcher *discover_dispatcher(void)
{
    wchar_t name[80];
    const DWORD pid = GetCurrentProcessId();
    if (swprintf(name, sizeof(name) / sizeof(name[0]), L"\\\\.\\pipe\\mapped-file-scope-%lu",
                 (unsigned long)pid) < 0) {
        return nullptr;
    }

    for (;;) {
        HANDLE pipe = CreateFileW(name, GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                  SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            const mapped_dispatcher *result = receive_dispatcher_pipe(pipe, pid);
            CloseHandle(pipe);
            return result;
        }

        const DWORD open_error = GetLastError();
        if (open_error == ERROR_PIPE_BUSY) {
            if (!WaitNamedPipeW(name, dispatcher_pipe_wait_ms) && GetLastError() != ERROR_FILE_NOT_FOUND) {
                return nullptr;
            }
            continue;
        }
        if (open_error != ERROR_FILE_NOT_FOUND) {
            return nullptr;
        }

        pipe = CreateNamedPipeW(name, PIPE_ACCESS_OUTBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1,
                                (DWORD)sizeof(const mapped_dispatcher *), 0, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            const DWORD create_error = GetLastError();
            if ((create_error == ERROR_ACCESS_DENIED || create_error == ERROR_PIPE_BUSY) &&
                WaitNamedPipeW(name, dispatcher_pipe_wait_ms)) {
                continue;
            }
            return nullptr;
        }

        if (start_dispatcher_pipe(pipe)) {
            return &local_dispatcher;
        }
        CloseHandle(pipe);
        return nullptr;
    }
}

static const mapped_dispatcher *get_dispatcher(void)
{
    const mapped_dispatcher *result = InterlockedCompareExchangePointer(&cached_dispatcher, nullptr, nullptr);
    if (!result) {
        AcquireSRWLockExclusive(&discovery_mutex);
        result = InterlockedCompareExchangePointer(&cached_dispatcher, nullptr, nullptr);
        if (!result) {
            result = compatible(discover_dispatcher());
            InterlockedExchangePointer(&cached_dispatcher, (void *)result);
        }
        ReleaseSRWLockExclusive(&discovery_mutex);
    }
    return result;
}

#else
// POSIX: native files, synchronous SIGBUS checkpoints and local socket owner.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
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

static pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;
struct wait_queue {
    size_t refs;
    pthread_cond_t condition;
};
static void lock_directory(void) { pthread_mutex_lock(&pool_mutex); }
static void unlock_directory(void) { pthread_mutex_unlock(&pool_mutex); }
static void release_queue(wait_queue *queue)
{
    if (queue && --queue->refs == 0) {
        pthread_cond_destroy(&queue->condition);
        free(queue);
    }
}

static uint32_t wait_file(wait_queue **slot)
{
    wait_queue *queue = *slot;
    if (!queue) {
        queue = malloc(sizeof *queue);
        if (!queue) return ENOMEM;
        int error = pthread_cond_init(&queue->condition, nullptr);
        if (error) {
            free(queue);
            return (uint32_t)error;
        }
        queue->refs = 1;
        *slot = queue;
    }
    // The queue can outlive an evicted entry until the last waiter wakes.
    ++queue->refs;
    int error = pthread_cond_wait(&queue->condition, &pool_mutex);
    release_queue(queue);
    return (uint32_t)error;
}

static void wake_file(wait_queue *queue)
{
    if (queue) pthread_cond_broadcast(&queue->condition);
}

static uint32_t memory_error(void) { return ENOMEM; }
static void restore_error(uint32_t error) { errno = (int)error; }
static void close_native(intptr_t file) { close((int)file); }

static uint32_t path_key(const char *path, char **key)
{
    if (*path == '/') {
        *key = strdup(path);
        return *key ? 0 : ENOMEM;
    }
    char *cwd = getcwd(nullptr, 0);
    if (!cwd) return errno;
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
    if (!S_ISREG(st->st_mode)) return EINVAL;
    if (st->st_size < 0 || (uintmax_t)st->st_size > PTRDIFF_MAX) return EOVERFLOW;
#if defined(__APPLE__)
    struct timespec time = st->st_mtimespec;
#else
    struct timespec time = st->st_mtim;
#endif
    *out = (metadata){.id = {(uint64_t)st->st_dev, (uint64_t)st->st_ino},
                      .size = (size_t)st->st_size, .seconds = time.tv_sec, .fraction = (uint32_t)time.tv_nsec};
    return 0;
}

static uint32_t open_native(const char *path, enum access_mode mode, intptr_t *file, metadata *out)
{
    int fd;
    do {
        fd = open(path, (mode == writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NONBLOCK);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return errno;
    struct stat st;
    uint32_t error = fstat(fd, &st) == 0 ? from_stat(&st, out) : (uint32_t)errno;
    if (error) close(fd);
    else *file = fd;
    return error;
}

static uint32_t inspect_path(const char *path, metadata *out)
{
    struct stat st;
    return stat(path, &st) == 0 ? from_stat(&st, out) : (uint32_t)errno;
}

static uint32_t map_native(entry *e)
{
    if (!e->baseline.size) return 0;
    void *p = mmap(nullptr, e->baseline.size, PROT_READ | (e->writable ? PROT_WRITE : 0),
                   MAP_SHARED, (int)e->file, 0);
    if (p == MAP_FAILED) return errno;
    e->bytes = p;
    return 0;
}

static uint32_t unmap_native(entry *e)
{
    if (e->bytes && munmap(e->bytes, e->baseline.size) != 0) return errno;
    e->bytes = nullptr;
    return 0;
}

static uint32_t resize_native(entry *e, size_t size)
{
    return ftruncate((int)e->file, (off_t)size) == 0 ? 0 : (uint32_t)errno;
}

static uint32_t flush_native(entry *e)
{
    if (e->bytes && msync(e->bytes, e->baseline.size, MS_SYNC) != 0) return errno;
    return 0;
}

static bool atomic_supported(unsigned width)
{
    return width == 4 ? __atomic_always_lock_free(4, nullptr) : __atomic_always_lock_free(8, nullptr);
}

static void atomic_native(entry *e, size_t at, unsigned width, const void *src, size_t n)
{
    uint8_t *p = e->bytes + at - at % width;
    if (width == 4) {
        uint32_t word = __atomic_load_n((uint32_t *)p, __ATOMIC_RELAXED);
        memcpy((uint8_t *)&word + at % width, src, n);
        mark_atomic_store();
        __atomic_store_n((uint32_t *)p, word, __ATOMIC_RELEASE);
    } else {
        uint64_t word = __atomic_load_n((uint64_t *)p, __ATOMIC_RELAXED);
        memcpy((uint8_t *)&word + at % width, src, n);
        mark_atomic_store();
        __atomic_store_n((uint64_t *)p, word, __ATOMIC_RELEASE);
    }
}

// The handler only reads lock-free atomics. It never needs to initialize TLS,
// including when a thread that has never used a guard receives SIGBUS.
typedef struct {
    _Atomic(pthread_t) owner;
    _Atomic(sigjmp_buf *) env;
    _Atomic(uintptr_t) base, length;
} checkpoint_slot;

static checkpoint_slot slots[32];
static thread_local checkpoint_slot *current;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static bool installed;
static pthread_key_t slot_key;

static void release_slot(void *ptr)
{
    checkpoint_slot *slot = ptr;
    atomic_store_explicit(&slot->env, nullptr, memory_order_release);
    atomic_store_explicit(&slot->owner, 0, memory_order_release);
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

static void dispatch(int signo, siginfo_t *info, void *context)
{
    int saved_errno = errno;
    if (info && synchronous_fault(info->si_code, context)) {
        pthread_t self = pthread_self();
        for (size_t i = 0; i < sizeof slots / sizeof slots[0]; ++i) {
            if (atomic_load_explicit(&slots[i].owner, memory_order_relaxed) == self) {
                sigjmp_buf *env = atomic_load_explicit(&slots[i].env, memory_order_acquire);
                uintptr_t base = atomic_load_explicit(&slots[i].base, memory_order_relaxed);
                uintptr_t length = atomic_load_explicit(&slots[i].length, memory_order_relaxed);
                if (env && (uintptr_t)info->si_addr - base < length) {
                    errno = saved_errno;
                    siglongjmp(*env, 1);
                }
                break;
            }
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

static void install(void)
{
    struct sigaction previous;
    if (!atomic_is_lock_free(&slots[0].owner) || !atomic_is_lock_free(&slots[0].env) ||
        !atomic_is_lock_free(&slots[0].base) || !atomic_is_lock_free(&slots[0].length) ||
        sigaction(SIGBUS, nullptr, &previous) != 0) {
        return;
    }
    struct sigaction action = {.sa_sigaction = dispatch, .sa_flags = SA_SIGINFO};
    if (previous.sa_handler == SIG_DFL) {
        if (sigemptyset(&action.sa_mask) != 0) return;
    } else {
#if defined(__ANDROID__) && defined(__LP64__)
        if (!android_system_handler(&previous)) return;
        action = previous;
        action.sa_sigaction = dispatch;
        atomic_store(&android_crash_handler, previous.sa_sigaction);
#else
        return;
#endif
    }
    if (pthread_key_create(&slot_key, release_slot) != 0) return;
    installed = sigaction(SIGBUS, &action, nullptr) == 0;
    if (!installed) pthread_key_delete(slot_key);
}

static void publish_range(const entry *e)
{
    atomic_store_explicit(&current->length, 0, memory_order_relaxed);
    atomic_store_explicit(&current->base, e ? (uintptr_t)e->bytes : 0, memory_order_relaxed);
    atomic_store_explicit(&current->length, e ? e->baseline.size : 0, memory_order_release);
}

static bool owner_arm(void *env)
{
    if (!current) {
        if (pthread_once(&once, install) != 0 || !installed) return false;
        pthread_t self = pthread_self();
        for (size_t i = 0; i < sizeof slots / sizeof slots[0]; ++i) {
            pthread_t vacant = 0;
            if (!atomic_compare_exchange_strong(&slots[i].owner, &vacant, self)) continue;
            if (pthread_setspecific(slot_key, &slots[i]) != 0) {
                release_slot(&slots[i]);
                return false;
            }
            current = &slots[i];
            break;
        }
        if (!current) return false;
    }
    publish_range(active.file);
    atomic_store_explicit(&current->env, env, memory_order_release);
    return true;
}

static void disarm_native(void)
{
    if (current) atomic_store_explicit(&current->env, nullptr, memory_order_release);
}

static mapped_file_status owner_recover(void)
{
    active.fault = true;
    disarm_native();
    sigset_t bus;
    if (sigemptyset(&bus) || sigaddset(&bus, SIGBUS) || pthread_sigmask(SIG_UNBLOCK, &bus, nullptr))
        return MAPPED_FILE_UNAVAILABLE;
    return MAPPED_FILE_FAULT;
}

static int owner_filter(const void *unused) { (void)unused; return 0; }

bool mapped_file_detail_arm(const mapped_file_detail_lease *lease, sigjmp_buf *env)
{
    const mapped_dispatcher *d = lease->owner;
    return d->arm(env);
}

mapped_file_status mapped_file_detail_recover(const mapped_file_detail_lease *lease)
{
    const mapped_dispatcher *d = lease->owner;
    return d->recover();
}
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
        sysctl(query, sizeof(query) / sizeof(query[0]), &process, &size, nullptr, 0) != 0 ||
        size != sizeof(process)) {
        return 0;
    }
    const int written = snprintf(address->sun_path, sizeof(address->sun_path), "%smfio-scope-%x-%llx-%lx",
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
                                 "mapped-file-scope-%ld", (long)getpid());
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
    return dlopen(image.dli_fname, RTLD_NOW | RTLD_NOLOAD) != nullptr;
}

static void *serve_dispatcher(void *context)
{
    const int listener = (int)(intptr_t)context;
    const mapped_dispatcher *reply = &local_dispatcher;
    for (;;) {
#if defined(__APPLE__)
        const int connection = accept(listener, nullptr, nullptr);
#else
        const int connection = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
#endif
        if (connection < 0) {
            const int error = errno;
            if (error == EINTR || error == ECONNABORTED) {
                continue;
            }
            if (error == EBADF || error == ENOTSOCK || error == EINVAL) {
                return nullptr;
            }
            // A failed accept must not strand the still-bound endpoint.
            const struct timespec delay = {.tv_nsec = 10000000};
            nanosleep(&delay, nullptr);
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
    if (!pin_dispatcher_image() || listen(listener, SOMAXCONN) != 0) {
        return false;
    }
    // Take the listener out of the host's process-directed signal delivery.
    sigset_t mask, previous;
    if (sigfillset(&mask) != 0 || pthread_sigmask(SIG_BLOCK, &mask, &previous) != 0) {
        return false;
    }
    pthread_t thread;
    const int status = pthread_create(&thread, nullptr, serve_dispatcher, (void *)(intptr_t)listener);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    if (status != 0) {
        return false;
    }
    pthread_detach(thread);
    return true;
}

static const mapped_dispatcher *receive_dispatcher(int connection)
{
    const mapped_dispatcher *result = nullptr;
#if defined(__APPLE__)

    const struct timeval timeout = {.tv_sec = 5};
    if (setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
        return nullptr;
    }
#else
    if (!dispatcher_peer_is_local(connection)) {
        return nullptr;
    }
#endif
    size_t received = 0;
    while (received < sizeof(result)) {
        const ssize_t count = recv(connection, (char *)&result + received, sizeof(result) - received, 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return nullptr;
        }
        received += (size_t)count;
    }
#if defined(__APPLE__)
    // connect can complete before accept establishes the server's peer PID.
    // Read the reply first and authenticate the peer before using the pointer.

    if (!dispatcher_peer_is_local(connection)) {
        return nullptr;
    }
#endif
    return result;
}

static const mapped_dispatcher *discover_dispatcher(void)
{
    struct sockaddr_un address = {0};
    const socklen_t length = dispatcher_address(&address);
    if (length == 0) {
        return nullptr;
    }

    // bind elects one owner. Retry only during the interval between bind and
    // listen, when the address exists but connections are still refused.
    for (unsigned attempt = 0; attempt < dispatcher_start_attempts; ++attempt) {
        const int connection = dispatcher_socket();
        if (connection < 0) {
            return nullptr;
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
            return nullptr;
        }

        const int listener = dispatcher_socket();
        if (listener < 0) {
            return nullptr;
        }
        const int bound = bind(listener, (const struct sockaddr *)&address, length);
        if (bound != 0) {
#if defined(__APPLE__)
            const int bind_error = errno;
            // Two binds can race after lookup and before the socket node is created.
            const bool already_bound = bind_error == EADDRINUSE || bind_error == EEXIST;
#else
            const bool already_bound = errno == EADDRINUSE;
#endif
            close(listener);
            if (!already_bound) {
                return nullptr;
            }
            const struct timespec delay = {.tv_nsec = 1000000};
            nanosleep(&delay, nullptr);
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
        return nullptr;
    }
    return nullptr;
}

static const mapped_dispatcher *get_dispatcher(void)
{
    const mapped_dispatcher *result = atomic_load_explicit(&cached_dispatcher, memory_order_acquire);
    if (!result) {
        pthread_mutex_lock(&discovery_mutex);
        result = atomic_load_explicit(&cached_dispatcher, memory_order_relaxed);
        if (!result) {
            result = compatible(discover_dispatcher());
            atomic_store_explicit(&cached_dispatcher, result, memory_order_release);
        }
        pthread_mutex_unlock(&discovery_mutex);
    }
    return result;
}
#endif
