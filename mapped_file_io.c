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
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#if !defined(_WIN32) && !defined(__ANDROID__)
#include <pthread.h>
#endif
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
    size_t readers, waiting_writers;
    bool backup_reserved, backup_copying;
    uint64_t used;
    bool writer, writable, retired, cached;
} entry;

typedef struct {
    size_t begin, end;
} flush_range;

enum { flush_range_capacity = 4 };
static entry *directory;
static uint64_t sequence;
static _Atomic size_t page_size;
enum edit_kind { overwrite, insert, erase, atomic_patch };
typedef struct {
    enum edit_kind kind;
    size_t at, count, order;
    uint8_t *payload;
} queued_edit;
typedef struct {
    size_t source, dest, count;
    const uint8_t *payload;
} write_piece;
typedef struct {
    write_piece *pieces;
    size_t count, size;
} write_plan;
static thread_local struct {
    entry *file;
    char *path;
    queued_edit *edits;
    size_t count, capacity;
    write_plan plan;
    bool file_locked;
    uint64_t generation;
    uint32_t edit_error;
    entry *backup;
    mapped_file_status failure;
    flush_range ranges[flush_range_capacity];
    size_t range_count;
    bool full_flush;
    bool write, dirty, fault, atomic_operation, atomic_store_attempted;
} active;

// Native operations return zero on success or a saved native error.
enum access_mode { attributes, readable, writable };
static uint32_t path_key(const char *, char **);
static uint32_t open_native(const char *, enum access_mode, intptr_t *, metadata *);
static uint32_t set_writer_lock(intptr_t file, bool acquire);
static uint32_t inspect_path(const char *, metadata *);
static void close_native(intptr_t);
static uint32_t map_native(entry *);
static uint32_t unmap_native(entry *);
static uint32_t resize_native(entry *, size_t);
static size_t native_page_size(void);
static uint32_t flush_view_native(uint8_t *, size_t);
static uint32_t sync_native(const entry *);
static void publish_range(const entry *);
static void atomic_native(entry *, size_t, unsigned, const void *, size_t);
static bool atomic_supported(unsigned);
static uint32_t memory_error(void);
static uint32_t native_error(void);
static void restore_error(uint32_t);
static void lock_directory(void);
static void unlock_directory(void);
static uint32_t wait_file(wait_queue **slot, entry *pending, intptr_t opened, int cancel_state);
static bool reserve_checkpoint(void);
static mapped_file_status owner_end(mapped_file_status, uint32_t *);
static void wake_file(wait_queue *queue);
static void release_queue(wait_queue *queue);
static void disarm_native(void);

#ifdef MAPPED_FILE_TEST_HOOKS
// Only the fault-injection test executable supplies these hooks.
extern uint32_t mapped_file_test_flush_error(void);
extern void mapped_file_test_after_flush(void);
#if !defined(_WIN32) && !defined(__ANDROID__)
extern void mapped_file_test_before_upgrade(void);
extern void mapped_file_test_before_dispose(void);
#endif
extern uint32_t mapped_file_test_backup_copy(void);
#ifndef _WIN32
extern uint32_t mapped_file_test_backup_dir_sync(void);
#endif
extern uint32_t mapped_file_test_resize_error(void);
extern void mapped_file_test_source_resize(void);
extern void mapped_file_test_backup_created(void);
extern void mapped_file_test_move(size_t source, size_t dest, size_t count);
extern uint32_t mapped_file_test_remap_error(void);
extern uint32_t mapped_file_test_view_flush(size_t, size_t);
extern uint32_t mapped_file_test_descriptor_sync(void);
#ifndef _WIN32
extern void mapped_file_test_edit_access(bool after_store_marker);
#endif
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

static void remove_binding(binding **link)
{
    binding *old = *link;
    if (old) {
        *link = old->next;
        free(old);
    }
}

static void forget_path(entry *e)
{
    binding **p = path_link(e, active.path);
    if (*p && (*p)->generation == active.generation) {
        remove_binding(p);
    }
}

// A reservation or waiting writer pins the identity even across native teardown.
static entry *new_entry_locked(const metadata *info)
{
    entry *e = calloc(1, sizeof *e);
    if (e) {
        e->baseline = *info;
        e->file = -1;
        e->next = directory;
        directory = e;
    }
    return e;
}

static void prune_identity_locked(entry *e)
{
    if (e->writer || e->waiting_writers || e->backup_reserved || e->file != -1) return;
    entry **link = &directory;
    while (*link != e) link = &(*link)->next;
    *link = e->next;
    release_queue(e->waiters);
    free(e);
}

static void dispose_locked(entry *e)
{
    e->writer = e->retired = true;
    e->cached = false;
    unlock_directory();
#if defined(MAPPED_FILE_TEST_HOOKS) && !defined(_WIN32) && !defined(__ANDROID__)
    mapped_file_test_before_dispose();
#endif
    unmap_native(e);
    close_native(e->file);
    lock_directory();
    while (e->paths) {
        remove_binding(&e->paths);
    }
    e->file = -1;
    e->bytes = nullptr;
    e->writer = e->retired = false;
    wake_file(e->waiters);
    prune_identity_locked(e);
}

static void cache_locked(entry *e)
{
#ifdef _WIN32
    // An idle mapped view would prevent callers from deleting or truncating the file.
    (void)e;
#else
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
#endif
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

// Creation and identity reservation share the admission lock.
static bool reserve_backup_locked(const metadata *info, uint32_t *error)
{
    entry *e = identity_entry(info);
    if (!e) {
        e = new_entry_locked(info);
        if (!e) *error = memory_error();
    }
    bool available = e && !e->backup_reserved && !e->writer;
    if (available) {
        e->backup_reserved = true;
        e->backup_copying = true;
        active.backup = e;
    }
    return available;
}

static void release_backup_locked(void)
{
    entry *e = active.backup;
    if (!e) return;
    active.backup = nullptr;
    e->backup_copying = false;
    e->backup_reserved = false;
    wake_file(e->waiters);
    prune_identity_locked(e);
}

static void release_pending_writer(entry *pending)
{
    if (!pending) return;
    --pending->waiting_writers;
    wake_file(pending->waiters);
    prune_identity_locked(pending);
}

#if !defined(_WIN32) && !defined(__ANDROID__)
static void cancel_reserved_scope(void *unused)
{
    (void)unused;
    uint32_t error = 0;
    if (active.file) owner_end(MAPPED_FILE_UNAVAILABLE, &error);
}

// The public lease cleanup is not installed yet. Release a completed
// reservation if restoring cancellation delivers a pending request.
static void restore_scope_cancellation(int previous)
{
    pthread_cleanup_push(cancel_reserved_scope, nullptr);
    pthread_setcancelstate(previous, nullptr);
    pthread_testcancel();
    pthread_cleanup_pop(0);
}
#endif

static mapped_file_status upgrade_writer_handle(entry *e, uint32_t *error)
{
#if defined(MAPPED_FILE_TEST_HOOKS) && !defined(_WIN32) && !defined(__ANDROID__)
    mapped_file_test_before_upgrade();
#endif
    intptr_t upgrade = -1;
    metadata info;
    *error = open_native(active.path, writable, &upgrade, &info);
    if (*error) return MAPPED_FILE_IO_ERROR;
    if (!same_identity(&info, &e->baseline)) {
        close_native(upgrade);
        return MAPPED_FILE_CHANGED;
    }
    *error = unmap_native(e);
    if (*error) {
        close_native(upgrade);
        return MAPPED_FILE_IO_ERROR;
    }
    close_native(e->file);
    e->file = upgrade;
    e->writable = true;
    return MAPPED_FILE_OK;
}

static mapped_file_status lock_writer_and_refresh(entry *e, uint32_t *error)
{
    if (!e->writable) {
        mapped_file_status status = upgrade_writer_handle(e, error);
        if (status != MAPPED_FILE_OK) return status;
    }
    *error = set_writer_lock(e->file, true);
    if (*error) return MAPPED_FILE_IO_ERROR;
    active.file_locked = true;

    metadata info;
    *error = inspect_path(active.path, &info);
    if (*error) return MAPPED_FILE_IO_ERROR;
    if (!same_identity(&info, &e->baseline)) return MAPPED_FILE_CHANGED;
    if (info.size != e->baseline.size) {
        *error = unmap_native(e);
        if (*error) return MAPPED_FILE_IO_ERROR;
    }
    // Directory lookups may read the identity while the writer holds the file.
    e->baseline.size = info.size;
    e->baseline.seconds = info.seconds;
    e->baseline.fraction = info.fraction;
    return MAPPED_FILE_OK;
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
    bool create = false;
    entry *pending = nullptr;
    mapped_file_status status = MAPPED_FILE_OK;
    int previous_cancel_state = 0;
#if !defined(_WIN32) && !defined(__ANDROID__)
    // Keep handles and reservations consistent until the lease can be released
    // by a cleanup handler. The admission wait remains a cancellation point.
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous_cancel_state);
#endif

    // 1. Check path access for each attempt before reusing a pooled mapping.
    lock_directory();
    for (;;) {
        if (opened == -1) {
            unlock_directory();
            *error = open_native(active.path, write ? writable : readable, &opened, &info);
            lock_directory();
            if (*error) {
                break;
            }
        }
        entry *e = path_entry(active.path);
        if (e && !same_identity(&e->baseline, &info)) {
            remove_binding(path_link(e, active.path));
            status = MAPPED_FILE_CHANGED;
            break;
        }
        if (!e) e = identity_entry(&info);
        if (pending && pending != e) {
            status = MAPPED_FILE_CHANGED;
            break;
        }
        if (e && (e->writer || e->retired || e->backup_copying ||
                  (write ? (e->backup_reserved || e->readers) : e->waiting_writers))) {
            if (write && !pending) {
                pending = e;
                ++e->waiting_writers;
            }
            *error = wait_file(&e->waiters, pending, opened, previous_cancel_state);
            if (*error) {
                break;
            }
            unlock_directory();
            close_native(opened);
            opened = -1;
            lock_directory();
            continue;
        }
        if (!e) {
            e = new_entry_locked(&info);
            if (!e) { *error = memory_error(); break; }
        }
        if (e->file == -1) {
            e->file = opened;
            opened = -1;
            e->writable = write;
            e->baseline = info;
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
    release_pending_writer(pending);
    unlock_directory();
    if (opened != -1) close_native(opened);
    if (*error || status != MAPPED_FILE_OK) {
        free(active.path);
        active.path = nullptr;
        status = *error ? MAPPED_FILE_IO_ERROR : status;
        goto restore_cancellation;
    }

    // 2. Prepare the mapping with the directory unlocked. The reservation
    // keeps the entry alive and gives a creator or writer exclusive access.
    entry *e = active.file;
    if (write) status = lock_writer_and_refresh(e, error);
    if (status == MAPPED_FILE_OK && !e->bytes && (write || create)) {
        *error = map_native(e);
        if (*error) status = MAPPED_FILE_IO_ERROR;
    }
    if (status != MAPPED_FILE_OK && active.file_locked) set_writer_lock(e->file, false);

    // 3. Relock the directory to publish the mapping or undo the reservation.
    lock_directory();
    if (status != MAPPED_FILE_OK) {
        forget_path(e);
        e->retired = true;
        if (!write) --e->readers;
        e->writer = false;
        if (!e->readers) dispose_locked(e);
        else wake_file(e->waiters);
    } else {
        cache_locked(e);
        if (create && !write) { e->writer = false; wake_file(e->waiters); }
        *bytes = e->bytes;
        *length = e->baseline.size;
    }
    unlock_directory();
    if (status != MAPPED_FILE_OK) {
        free(active.path);
        memset(&active, 0, sizeof active);
    }
restore_cancellation:
#if !defined(_WIN32) && !defined(__ANDROID__)
    restore_scope_cancellation(previous_cancel_state);
#endif
    if (status != MAPPED_FILE_OK) return status;
    if (!reserve_checkpoint()) return owner_end(MAPPED_FILE_UNAVAILABLE, error);
    return MAPPED_FILE_OK;
}

// A range list contains only pages touched by in-place stores. A resize or an
// overflow of the list uses the existing full-view flush for this scope.
static void record_flush_range(size_t at, size_t count, size_t size)
{
    active.dirty = true;
    if (active.full_flush) return;
    size_t page = atomic_load_explicit(&page_size, memory_order_relaxed);
    if (!page) {
        page = native_page_size();
        if (!page) {
            active.full_flush = true;
            return;
        }
        atomic_store_explicit(&page_size, page, memory_order_relaxed);
    }
    size_t begin = at - at % page;
    size_t end = at + count;
    size_t remainder = end % page;
    if (remainder) {
        size_t padding = page - remainder;
        end += padding < size - end ? padding : size - end;
    }

    flush_range *ranges = active.ranges;
    size_t first = 0, used = active.range_count;
    while (first < used && ranges[first].end < begin) ++first;
    size_t next = first;
    if (next < used && ranges[next].begin <= end) {
        if (ranges[next].begin < begin) begin = ranges[next].begin;
        do {
            if (ranges[next].end > end) end = ranges[next].end;
            ++next;
        } while (next < used && ranges[next].begin <= end);
    } else if (used == flush_range_capacity) {
        active.full_flush = true;
        return;
    }
    if (next < used && next != first + 1)
        memmove(ranges + first + 1, ranges + next, (used - next) * sizeof *ranges);
    ranges[first] = (flush_range){begin, end};
    active.range_count = first + 1 + used - next;
}

static uint32_t flush_file(const entry *e, const flush_range *ranges, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        size_t begin = ranges[i].begin, length = ranges[i].end - begin;
#ifdef MAPPED_FILE_TEST_HOOKS
        uint32_t injected = mapped_file_test_view_flush(begin, length);
        if (injected) return injected;
#endif
        uint32_t error = flush_view_native(e->bytes + begin, length);
        if (error) return error;
    }
#ifdef MAPPED_FILE_TEST_HOOKS
    uint32_t injected = mapped_file_test_descriptor_sync();
    if (injected) return injected;
#endif
    return sync_native(e);
}

static uint32_t flush_full(const entry *e)
{
    flush_range range = {0, e->baseline.size};
    return flush_file(e, &range, e->bytes ? 1 : 0);
}

static mapped_file_status release_scope(mapped_file_status status, bool retry_requested, uint32_t *error)
{
    entry *e = active.file;
    disarm_native();
    metadata now = {};
    bool stale = (active.write && status != MAPPED_FILE_OK) || active.fault || active.edit_error ||
                 (retry_requested && !active.dirty && !active.failure);
    bool forget = status == MAPPED_FILE_CHANGED;
    if (active.edit_error) *error = active.edit_error;
    if (status == MAPPED_FILE_OK && !active.fault) {
        if (active.dirty) {
#ifdef MAPPED_FILE_TEST_HOOKS
            *error = mapped_file_test_flush_error();
            if (!*error)
#endif
                *error = active.full_flush ? flush_full(e)
                                           : flush_file(e, active.ranges, active.range_count);
#ifdef MAPPED_FILE_TEST_HOOKS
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
    if (active.file_locked) {
        uint32_t unlock_error = set_writer_lock(e->file, false);
        if (unlock_error) {
            stale = true; // Closing the retired handle releases any remaining lock.
            if (!*error) *error = unlock_error;
            if (status == MAPPED_FILE_OK) status = MAPPED_FILE_IO_ERROR;
        }
    }
    lock_directory();
    release_backup_locked();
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
    return status;
}

static mapped_file_status final_status(mapped_file_status status, mapped_file_status requested,
                                       uint32_t *error)
{
    if (status == MAPPED_FILE_OK)
        status = active.fault ? MAPPED_FILE_FAULT : requested;
    if (active.failure) {
        status = active.failure;
        if (active.edit_error) *error = active.edit_error;
    }
    if (active.atomic_store_attempted && (status != MAPPED_FILE_OK || active.fault))
        return MAPPED_FILE_WRITE_UNCONFIRMED;
    if (active.dirty && status != MAPPED_FILE_OK && !active.atomic_operation)
        return MAPPED_FILE_PARTIAL_WRITE;
    return status;
}

static mapped_file_status finish_scope(mapped_file_status status, mapped_file_status requested,
                                       bool retry_requested, bool *can_retry, uint32_t *error)
{
    status = release_scope(status, retry_requested, error);
    if (can_retry) {
        *can_retry = !active.dirty && !active.failure &&
                     ((active.fault && status == MAPPED_FILE_FAULT) ||
                      (retry_requested && !active.fault && status == MAPPED_FILE_OK));
    }
    status = final_status(status, requested, error);
    for (size_t i = 0; i < active.count; ++i) free(active.edits[i].payload);
    free(active.edits);
    free(active.plan.pieces);
    free(active.path);
    memset(&active, 0, sizeof active);
    return status;
}

static mapped_file_status owner_end(mapped_file_status status, uint32_t *error)
{
    return finish_scope(status, MAPPED_FILE_OK, false, nullptr, error);
}

static mapped_file_status owner_finish_attempt(mapped_file_status status, mapped_file_status requested,
                                               bool *retry, uint32_t *error)
{
    return finish_scope(status, requested, *retry, retry, error);
}

// A mapped load can fault while preparing the word. Keep the marker between
// those reads and the single native store, including across signal recovery.
static inline void mark_atomic_store(void)
{
    atomic_signal_fence(memory_order_seq_cst);
    active.atomic_store_attempted = true;
    atomic_signal_fence(memory_order_seq_cst);
#if defined(MAPPED_FILE_TEST_HOOKS) && !defined(_WIN32)
    mapped_file_test_edit_access(true);
#endif
}

static mapped_file_status queue_memory_error(void)
{
    active.edit_error = memory_error();
    restore_error(active.edit_error);
    return active.failure = MAPPED_FILE_IO_ERROR;
}

static mapped_file_status owner_edit(enum edit_kind kind, uint64_t offset,
                                     const void *source, size_t count)
{
    if (!active.write) return MAPPED_FILE_UNAVAILABLE;
    if (active.failure) {
        if (active.edit_error) restore_error(active.edit_error);
        return active.failure;
    }
    size_t size = active.file->baseline.size;
    if (offset > size || count > PTRDIFF_MAX || (kind != insert && count > size - offset) ||
        (kind != erase && count && !source))
        return active.failure = MAPPED_FILE_INVALID_ARGUMENT;
    if (!count) return MAPPED_FILE_OK;
    if (active.count == active.capacity) {
        size_t capacity = active.capacity ? active.capacity * 2 : 4;
        if (active.capacity > SIZE_MAX / 2 || capacity > SIZE_MAX / sizeof(queued_edit)) return queue_memory_error();
        queued_edit *edits = realloc(active.edits, capacity * sizeof *edits);
        if (!edits) return queue_memory_error();
        active.edits = edits;
        active.capacity = capacity;
    }
    uint8_t *payload = nullptr;
    if (kind != erase) {
        payload = malloc(count);
        if (!payload) return queue_memory_error();
        memcpy(payload, source, count);
    }
    active.edits[active.count] = (queued_edit){kind, (size_t)offset, count, active.count, payload};
    ++active.count;
    return MAPPED_FILE_OK;
}

static int compare_edit(const void *left, const void *right)
{
    const queued_edit *a = left, *b = right;
    if (a->at != b->at) return a->at < b->at ? -1 : 1;
    return (a->order > b->order) - (a->order < b->order);
}

// Active overwrites are ordered by enqueue order. The newest covering write
// supplies the bytes until its end or the next edit boundary.
static void push_overwrite(queued_edit **heap, size_t count, queued_edit *edit)
{
    size_t i = count;
    while (i && heap[(i - 1) / 2]->order < edit->order) {
        heap[i] = heap[(i - 1) / 2];
        i = (i - 1) / 2;
    }
    heap[i] = edit;
}

static void pop_overwrite(queued_edit **heap, size_t remaining)
{
    queued_edit *last = heap[remaining];
    size_t i = 0;
    while (i < remaining / 2) {
        size_t child = 2 * i + 1;
        if (child + 1 < remaining && heap[child + 1]->order > heap[child]->order) ++child;
        if (last->order >= heap[child]->order) break;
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

static mapped_file_status plan_edits(write_plan *plan, size_t original)
{
    size_t count = active.count;
    // At most two boundaries per edit, plus one payload piece per insertion.
    if (count > (SIZE_MAX / sizeof(write_piece) - 1) / 3) return queue_memory_error();
    plan->pieces = calloc(3 * count + 1, sizeof *plan->pieces);
    queued_edit **heap = malloc(count * sizeof *heap);
    if (!plan->pieces || !heap) { free(heap); return queue_memory_error(); }
    qsort(active.edits, count, sizeof *active.edits, compare_edit);
    size_t at = 0, next = 0, erased_until = 0, used = 0;
    bool fits = true;
    for (;;) {
        while (next < count && active.edits[next].at == at) {
            queued_edit *edit = &active.edits[next++];
            switch (edit->kind) {
            case insert: fits = append_piece(plan, 0, edit->payload, edit->count); break;
            case erase:
                if (at + edit->count > erased_until) erased_until = at + edit->count;
                break;
            case overwrite: push_overwrite(heap, used++, edit); break;
            case atomic_patch: abort(); // Atomic patches bypass the planner.
            }
            if (!fits) break;
        }
        if (!fits || at == original) break;
        while (used && heap[0]->at + heap[0]->count <= at) pop_overwrite(heap, --used);
        size_t end = next < count ? active.edits[next].at : original;
        if (at < erased_until) {
            if (end > erased_until) end = erased_until;
        } else {
            const uint8_t *payload = nullptr;
            if (used) {
                const queued_edit *edit = heap[0];
                if (end > edit->at + edit->count) end = edit->at + edit->count;
                payload = edit->payload + (at - edit->at);
            }
            fits = append_piece(plan, at, payload, end - at);
            if (!fits) break;
        }
        at = end;
    }
    free(heap);
    return fits ? MAPPED_FILE_OK : MAPPED_FILE_INVALID_ARGUMENT;
}

static uint32_t resize_batch(entry *e, size_t size)
{
    publish_range(nullptr);
    uint32_t error = unmap_native(e);
#ifdef MAPPED_FILE_TEST_HOOKS
    if (!error) error = mapped_file_test_resize_error();
#endif
    if (!error) error = resize_native(e, size);
    if (error) return error;
    active.dirty = active.full_flush = true;
    e->baseline.size = size;
#ifdef MAPPED_FILE_TEST_HOOKS
    error = mapped_file_test_remap_error();
    if (error) return error;
#endif
    error = map_native(e);
    if (!error) publish_range(e);
    return error;
}

static void move_piece(entry *e, const write_piece *piece)
{
#ifdef MAPPED_FILE_TEST_HOOKS
    mapped_file_test_move(piece->source, piece->dest, piece->count);
#endif
    record_flush_range(piece->dest, piece->count, e->baseline.size);
#if defined(MAPPED_FILE_TEST_HOOKS) && !defined(_WIN32)
    mapped_file_test_edit_access(false);
#endif
    memmove(e->bytes + piece->dest, e->bytes + piece->source, piece->count);
}

static mapped_file_status apply_edits(void)
{
    if (active.failure || !active.count) return active.failure;
    entry *e = active.file;
    metadata now;
    active.edit_error = inspect_path(active.path, &now);
    if (active.edit_error) return MAPPED_FILE_IO_ERROR;
    bool stale = false;
    mapped_file_status status = validate(e, &now, true, &stale);
    if (status != MAPPED_FILE_OK) return status;

    queued_edit *first = active.edits;
    if (first->kind == atomic_patch) {
        active.atomic_operation = true;
        bool fits = false;
        for (unsigned width = 4; width <= 8; width *= 2) {
            size_t start = first->at - first->at % width;
            if (width > e->baseline.size - start || first->count > width - first->at % width) continue;
            fits = true;
            if (!atomic_supported(width)) continue;
            record_flush_range(start, width, e->baseline.size);
            atomic_native(e, first->at, width, first->payload, first->count);
            return MAPPED_FILE_OK;
        }
        return fits ? MAPPED_FILE_UNSUPPORTED : MAPPED_FILE_INVALID_ARGUMENT;
    }
    bool only_overwrites = true;
    for (size_t i = 0; i < active.count; ++i)
        if (active.edits[i].kind != overwrite) { only_overwrites = false; break; }
    if (only_overwrites) {
        for (size_t i = 0; i < active.count; ++i) {
            const queued_edit *edit = &active.edits[i];
            record_flush_range(edit->at, edit->count, e->baseline.size);
            memcpy(e->bytes + edit->at, edit->payload, edit->count);
        }
        return MAPPED_FILE_OK;
    }
    write_plan *plan = &active.plan;
    size_t original = e->baseline.size;
    status = plan_edits(plan, original);
    if (status != MAPPED_FILE_OK) return status;
    if (plan->size > original) {
        active.edit_error = resize_batch(e, plan->size);
        if (active.edit_error) return MAPPED_FILE_IO_ERROR;
    }

    // Original ranges retain their relative order. Move left from the front
    // and right from the back, so each source survives until its one move.
    for (size_t i = 0; i < plan->count; ++i) {
        const write_piece *p = &plan->pieces[i];
        if (!p->payload && p->dest < p->source) move_piece(e, p);
    }
    for (size_t i = plan->count; i > 0; --i) {
        const write_piece *p = &plan->pieces[i - 1];
        if (!p->payload && p->dest > p->source) move_piece(e, p);
    }
    for (size_t i = 0; i < plan->count; ++i) {
        const write_piece *p = &plan->pieces[i];
        if (p->payload) {
            record_flush_range(p->dest, p->count, e->baseline.size);
            memcpy(e->bytes + p->dest, p->payload, p->count);
        }
    }
    if (plan->size < original) active.edit_error = resize_batch(e, plan->size);
    return active.edit_error ? MAPPED_FILE_IO_ERROR : MAPPED_FILE_OK;
}

static bool same_snapshot(const metadata *before, const metadata *now)
{
    return same_identity(before, now) && before->size == now->size && same_time(before, now);
}

static uint32_t create_snapshot(const char *, metadata *);
static mapped_file_status prepare_backup(const char *name, uint32_t *error)
{
    if (!*name) return MAPPED_FILE_INVALID_ARGUMENT;
    const char *separator = strrchr(active.path, '/');
    bool absolute = *name == '/';
#if defined(_WIN32)
    const char *backslash = strrchr(active.path, '\\');
    if (backslash && (!separator || backslash > separator)) separator = backslash;
    absolute |= *name == '\\' || (name[1] == ':' && (name[2] == '/' || name[2] == '\\'));
    if (name[1] == ':' && !absolute) return MAPPED_FILE_INVALID_ARGUMENT;
#endif
    size_t prefix = !absolute && separator ? (size_t)(separator - active.path + 1) : 0;
    size_t name_size = strlen(name) + 1;
    if (prefix > SIZE_MAX - name_size) return MAPPED_FILE_INVALID_ARGUMENT;
    char *destination = malloc(prefix + name_size);
    if (!destination) { *error = memory_error(); return MAPPED_FILE_IO_ERROR; }
    memcpy(destination, active.path, prefix);
    memcpy(destination + prefix, name, name_size);
    mapped_file_status status = MAPPED_FILE_OK;
    metadata copy, now;
    *error = create_snapshot(destination, &copy);
    if (!*error) *error = inspect_path(destination, &now);
    if (!*error && (!same_identity(&now, &copy) || now.size != active.file->baseline.size))
        status = MAPPED_FILE_CHANGED;
    if (!*error && status == MAPPED_FILE_OK) {
        *error = inspect_path(active.path, &now);
        if (!*error && !same_snapshot(&now, &active.file->baseline)) status = MAPPED_FILE_CHANGED;
    }
    free(destination);
    if (*error) return MAPPED_FILE_IO_ERROR;
    if (status == MAPPED_FILE_OK) {
        lock_directory();
        active.backup->backup_copying = false;
        wake_file(active.backup->waiters);
        unlock_directory();
    }
    return status;
}
#if !defined(_WIN32) && !defined(__ANDROID__)
// The lease is still being constructed. Deliver pending cancellation after
// the temporary snapshot handle, mapping and admission lock are released.
static mapped_file_status backup_for_scope(const char *name, uint32_t *error)
{
    int previous;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous);
    mapped_file_status status = prepare_backup(name, error);
    restore_scope_cancellation(previous);
    return status;
}
#else
#define backup_for_scope prepare_backup
#endif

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
    mapped_file_status (*backup)(const char *, uint32_t *);
    mapped_file_status (*commit)(void);
    mapped_file_status (*finish)(mapped_file_status, mapped_file_status, bool *, uint32_t *);
} mapped_dispatcher;
static const mapped_dispatcher *get_dispatcher(void);
static bool owner_nested(void) { return active.file != nullptr; }
static bool owner_arm(void *);
static mapped_file_status owner_recover(void);
static int owner_filter(const void *);
static mapped_file_status guarded_commit(void)
{
#ifdef _WIN32
    __try {
        return apply_edits();
    } __except (owner_filter(GetExceptionInformation())) {
        return MAPPED_FILE_FAULT;
    }
#else
    sigjmp_buf env;
    if (sigsetjmp(env, 0)) return owner_recover();
    owner_arm(&env);
    mapped_file_status status = apply_edits();
    disarm_native();
    return status;
#endif
}
#ifndef MAPPED_FILE_TEST_ABI_VERSION
enum { dispatcher_version = 1 };
#else
enum { dispatcher_version = MAPPED_FILE_TEST_ABI_VERSION };
#endif

static const mapped_dispatcher local_dispatcher = {
    dispatcher_version, sizeof(mapped_dispatcher), owner_begin, owner_end, owner_edit,
    owner_arm, owner_recover, owner_filter, owner_nested, backup_for_scope, guarded_commit, owner_finish_attempt
};

static const mapped_dispatcher *compatible(const mapped_dispatcher *d)
{
    return d && d->version == dispatcher_version && d->size == sizeof(*d) ? d : nullptr;
}

static bool carries_native_error(mapped_file_status status)
{
    return status == MAPPED_FILE_IO_ERROR || status == MAPPED_FILE_PARTIAL_WRITE ||
           status == MAPPED_FILE_WRITE_UNCONFIRMED;
}

void mapped_file_detail_request_exit(volatile mapped_file_detail_request *request,
                                     mapped_file_status status, bool retry)
{
    request->native_error = carries_native_error(status) ? native_error() : 0;
    request->status = status == MAPPED_FILE_OK ? MAPPED_FILE_INVALID_ARGUMENT : status;
    request->retry = retry;
}

mapped_file_detail_lease mapped_file_detail_begin(mapped_file_detail_scope *scope)
{
    const mapped_dispatcher *d = get_dispatcher();
    mapped_file_detail_lease lease = {.scope = scope};
    uint32_t error = 0;
    scope->status = d ? d->begin(scope->args.path, false, &lease.bytes, &lease.length, &error) : MAPPED_FILE_UNAVAILABLE;
    if (scope->status == MAPPED_FILE_OK) lease.owner = d;
    else *scope->output = scope->status;
    scope->native_error = error;
    if (error) restore_error(error);
    return lease;
}

mapped_file_detail_writer mapped_file_detail_write_begin(const char *path, mapped_file_status *output,
                                                         const char *backup_path)
{
    const mapped_dispatcher *d = get_dispatcher();
    const uint8_t *bytes;
    size_t length;
    uint32_t error = 0;
    *output = d ? d->begin(path, true, &bytes, &length, &error) : MAPPED_FILE_UNAVAILABLE;
    if (*output == MAPPED_FILE_OK && backup_path) {
        *output = d->backup(backup_path, &error);
        if (*output != MAPPED_FILE_OK) {
            uint32_t ignored = 0;
            d->end(*output, &ignored);
        }
    }
    if (error) restore_error(error);
    return (mapped_file_detail_writer){*output == MAPPED_FILE_OK ? d : nullptr, output};
}

void mapped_file_detail_abandon(mapped_file_detail_writer *lease)
{
    const mapped_dispatcher *d = lease->owner;
    if (d) {
        uint32_t ignored = 0;
        *lease->output = d->end(MAPPED_FILE_UNAVAILABLE, &ignored);
    }
}

void mapped_file_detail_commit(mapped_file_detail_writer *lease)
{
    const mapped_dispatcher *d = lease->owner;
#if !defined(_WIN32) && !defined(__ANDROID__)
    int previous;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous);
#endif
    mapped_file_status status = d->commit();
    uint32_t error = 0;
    status = d->end(status, &error);
    *lease->output = status;
    lease->owner = nullptr;
#if !defined(_WIN32) && !defined(__ANDROID__)
    pthread_setcancelstate(previous, nullptr);
#endif
    if (error || carries_native_error(status)) restore_error(error);
}

void mapped_file_detail_end(mapped_file_detail_lease *lease, const volatile mapped_file_detail_request *request)
{
    const mapped_dispatcher *d = lease->owner;
    if (!d) return;
    mapped_file_detail_scope *scope = lease->scope;
    scope->retry = request->retry && scope->args.remaining;
    uint32_t error = 0;
#if !defined(_WIN32) && !defined(__ANDROID__)
    int previous;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous);
#endif
    scope->status = d->finish(scope->status, request->status, &scope->retry, &error);
    if (!error && carries_native_error(scope->status)) error = request->native_error;
    scope->native_error = error;
    *scope->output = scope->status;
    scope->retry = scope->retry && scope->args.remaining;
#if !defined(_WIN32) && !defined(__ANDROID__)
    pthread_setcancelstate(previous, nullptr);
#endif
    if (error || carries_native_error(scope->status)) restore_error(error);
}

#ifndef _WIN32
void mapped_file_detail_cancel(void *context)
{
    mapped_file_detail_lease *lease = context;
    const mapped_dispatcher *d = lease->owner;
    uint32_t error = 0;
    d->end(MAPPED_FILE_UNAVAILABLE, &error);
}
#endif

void mapped_file_detail_advance(mapped_file_detail_scope *scope)
{
    if (scope->phase == mapped_file_detail_attempt) {
        scope->phase = scope->status == MAPPED_FILE_OK ? mapped_file_detail_finished
                                                      : mapped_file_detail_report;
        return;
    }

    // A nested scope in the hook may have used the same output variable.
    *scope->output = scope->status;
    if (scope->native_error || carries_native_error(scope->status)) restore_error(scope->native_error);
    if (scope->retry) {
        --scope->args.remaining;
        scope->retry = false;
        scope->phase = mapped_file_detail_attempt;
    } else {
        scope->phase = mapped_file_detail_finished;
    }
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
    mapped_file_status scope_status;
    MAPPED_FILE_WRITE(path, scope_status) {
        d->edit(atomic_patch, at, src, n);
    } END_WRITE;
    return scope_status;
}

#if defined(_WIN32)
// Windows: native files, SEH and process owner discovery.
static uint32_t set_writer_lock(intptr_t file, bool acquire)
{
    OVERLAPPED range = {};
    BOOL ok = acquire ? LockFileEx((HANDLE)file, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &range)
                      : UnlockFileEx((HANDLE)file, 0, MAXDWORD, MAXDWORD, &range);
    return ok ? 0 : GetLastError();
}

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

static uint32_t wait_file(wait_queue **slot, [[maybe_unused]] entry *pending,
                          [[maybe_unused]] intptr_t opened, [[maybe_unused]] int cancel_state)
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
static uint32_t native_error(void) { return GetLastError(); }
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

static uint32_t handle_metadata(HANDLE h, metadata *out)
{
    DWORD error;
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
            return 0;
        }
    }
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
#ifdef MAPPED_FILE_TEST_HOOKS
    if (e == active.file) mapped_file_test_source_resize();
#endif
    FILE_END_OF_FILE_INFO extent = {};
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

static uint32_t create_snapshot(const char *destination, metadata *captured)
{
    wchar_t *name;
    uint32_t error = wide_path(destination, &name);
    if (error) return error;
    for (wchar_t *p = name; *p; ++p) if (*p == L'/') *p = L'\\';
    wchar_t *leaf = wcsrchr(name, L'\\');
    if (!leaf || !leaf[1] || wcschr(leaf + 1, L':')) { free(name); return ERROR_INVALID_NAME; }
    HANDLE source = (HANDLE)active.file->file;
    if (!FlushFileBuffers(source)) error = GetLastError();
    HANDLE file = INVALID_HANDLE_VALUE;
    lock_directory();
    if (!error) {
        file = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) error = GetLastError();
#ifdef MAPPED_FILE_TEST_HOOKS
        else mapped_file_test_backup_created();
#endif
    }
    free(name);
    if (!error) error = handle_metadata(file, captured);
    if (!error && !reserve_backup_locked(captured, &error) && !error) error = ERROR_BUSY;
    unlock_directory();
    if (file == INVALID_HANDLE_VALUE) return error;
    entry copy = {.file = (intptr_t)file, .writable = true, .baseline.size = active.file->baseline.size};
    if (!error) error = resize_native(&copy, copy.baseline.size);
    if (!error) error = map_native(&copy);
    LARGE_INTEGER start = {};
    if (!error && !SetFilePointerEx(source, start, nullptr, FILE_BEGIN)) error = GetLastError();
    for (size_t at = 0; !error && at < copy.baseline.size;) {
        size_t left = copy.baseline.size - at;
        DWORD count = left > 1024 * 1024 ? 1024 * 1024 : (DWORD)left, received;
        if (!ReadFile(source, copy.bytes + at, count, &received, nullptr)) error = GetLastError();
        else if (!received) error = ERROR_HANDLE_EOF;
        else at += received;
#ifdef MAPPED_FILE_TEST_HOOKS
        if (!error) error = mapped_file_test_backup_copy();
#endif
    }
    if (!error) error = flush_full(&copy);
    DWORD unmap = unmap_native(&copy);
    if (!error) error = unmap;
    if (!CloseHandle(file) && !error) error = GetLastError();
    return error;
}

static bool atomic_supported(unsigned width) { return width == 4 || sizeof(void *) == 8; }
static void atomic_native(entry *e, size_t at, unsigned width, const void *src, size_t n)
{
    // Mapping bases are page-aligned. Round the file offset down to a word boundary.
    void *p = e->bytes + (at - at % width);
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
static bool reserve_checkpoint(void) { return true; }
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

enum { dispatcher_pipe_wait_ms = 5000 };
static SRWLOCK discovery_mutex = SRWLOCK_INIT;
static PVOID volatile cached_dispatcher;

int mapped_file_detail_filter(const void *exception)
{
    // Scope entry already published the owner. Reading it here keeps the SEH
    // filter independent of the caller's ASan-instrumented stack frame.
    const mapped_dispatcher *d = InterlockedCompareExchangePointer(&cached_dispatcher, nullptr, nullptr);
    return d->filter(exception);
}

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
#ifdef __ANDROID__
#include <android/dlext.h>
#endif
#if defined(__APPLE__)
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <poll.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#else
#include <sys/auxv.h>
#endif

#ifdef __APPLE__
#include <sys/file.h>
#endif

static uint32_t set_writer_lock(intptr_t file, bool acquire)
{
    int rc;
    do {
#ifdef __APPLE__
        rc = flock((int)file, acquire ? LOCK_EX : LOCK_UN);
#else
        struct flock range = {.l_type = acquire ? F_WRLCK : F_UNLCK, .l_whence = SEEK_SET};
        rc = fcntl((int)file, acquire ? F_OFD_SETLKW : F_OFD_SETLK, &range);
#endif
    } while (rc < 0 && errno == EINTR);
    return rc == 0 ? 0 : (uint32_t)errno;
}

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

typedef struct {
    wait_queue *queue;
    entry *pending;
    intptr_t opened;
    int cancel_state;
} admission_wait;

static void cancel_admission(void *context)
{
    admission_wait *wait = context;
    release_queue(wait->queue);
    release_pending_writer(wait->pending);
    unlock_directory();
    if (wait->opened != -1) close_native(wait->opened);
    free(active.path);
}

// pthread_cleanup_push may establish a jump point. Keep queue construction
// outside that frame and release the same retained reference on either exit.
static uint32_t wait_for_admission(admission_wait wait)
{
    int error;
    pthread_cleanup_push(cancel_admission, &wait);
#ifndef __ANDROID__
    pthread_setcancelstate(wait.cancel_state, nullptr);
#endif
    error = pthread_cond_wait(&wait.queue->condition, &pool_mutex);
#ifndef __ANDROID__
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
#endif
    pthread_cleanup_pop(0);
    release_queue(wait.queue);
    return (uint32_t)error;
}

static uint32_t wait_file(wait_queue **slot, entry *pending, intptr_t opened, int cancel_state)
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
    return wait_for_admission((admission_wait){queue, pending, opened, cancel_state});
}

static void wake_file(wait_queue *queue)
{
    if (queue) pthread_cond_broadcast(&queue->condition);
}

static uint32_t memory_error(void) { return ENOMEM; }
static uint32_t native_error(void) { return (uint32_t)errno; }
static void restore_error(uint32_t error) { errno = (int)error; }
static void close_native(intptr_t file) { close((int)file); }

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
    if (fd < 0) return native_error();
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
    if (p == MAP_FAILED) return native_error();
    e->bytes = p;
    return 0;
}

static uint32_t unmap_native(entry *e)
{
    if (e->bytes && munmap(e->bytes, e->baseline.size) != 0) return native_error();
    e->bytes = nullptr;
    return 0;
}

static uint32_t resize_native(entry *e, size_t size)
{
#ifdef MAPPED_FILE_TEST_HOOKS
    if (e == active.file) mapped_file_test_source_resize();
#endif
    return ftruncate((int)e->file, (off_t)size) == 0 ? 0 : (uint32_t)errno;
}

static uint32_t sync_file(int fd)
{
    int result;
    do { result = fsync(fd); } while (result && errno == EINTR);
    return result ? (uint32_t)errno : 0;
}

static size_t native_page_size(void)
{
    long size = sysconf(_SC_PAGESIZE);
    return size > 0 ? (size_t)size : 0;
}

static uint32_t flush_view_native(uint8_t *bytes, size_t length)
{
    return msync(bytes, length, MS_SYNC) == 0 ? 0 : (uint32_t)errno;
}

static uint32_t sync_native(const entry *e)
{
    return sync_file((int)e->file);
}

static uint32_t create_snapshot_at(int dir_fd, const char *name, metadata *captured)
{
    int source = (int)active.file->file;
    uint32_t error = sync_file(source);
    if (error) return error;
    int fd;
    lock_directory();
    do {
        fd = openat(dir_fd, name, O_CREAT | O_EXCL | O_CLOEXEC | O_RDWR, 0600);
    } while (fd < 0 && errno == EINTR);
    struct stat st;
#ifdef MAPPED_FILE_TEST_HOOKS
    if (fd >= 0) mapped_file_test_backup_created();
#endif
    error = fd >= 0 && fstat(fd, &st) == 0 ? from_stat(&st, captured) : (uint32_t)errno;
    if (!error && !reserve_backup_locked(captured, &error) && !error) error = EBUSY;
    unlock_directory();
    if (fd < 0) return error;
    entry copy = {.file = fd, .writable = true, .baseline.size = active.file->baseline.size};
    if (!error) error = resize_native(&copy, copy.baseline.size);
    if (!error) error = map_native(&copy);
    // Read into the mapped destination via the kernel. A short or failed
    // transfer never authorizes editing the original.
    for (size_t at = 0; !error && at < copy.baseline.size;) {
        size_t count = copy.baseline.size - at;
        if (count > 1024 * 1024) count = 1024 * 1024;
        ssize_t n = pread(source, copy.bytes + at, count, (off_t)at);
        if (n > 0) at += (size_t)n;
        else if (!n || errno != EINTR) error = n ? (uint32_t)errno : EIO;
#ifdef MAPPED_FILE_TEST_HOOKS
        if (!error) error = mapped_file_test_backup_copy();
#endif
    }
    if (!error) error = flush_full(&copy);
    uint32_t unmap = unmap_native(&copy);
    if (!error) error = unmap;
    if (close(fd) && !error) error = native_error();
    return error;
}

static uint32_t create_snapshot(const char *destination, metadata *captured)
{
    const char *slash = strrchr(destination, '/');
    char *parent = slash ? strndup(destination, (size_t)(slash - destination) + 1) : nullptr;
    if (slash && !parent) return memory_error();
    int dir_fd;
    do {
        dir_fd = open(parent ? parent : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (dir_fd < 0 && errno == EINTR);
    uint32_t error = dir_fd < 0 ? native_error() : 0;
    free(parent);
    if (error) return error;
    // Create and sync through the same directory handle even if its path moves.
    error = create_snapshot_at(dir_fd, slash ? slash + 1 : destination, captured);
#ifdef MAPPED_FILE_TEST_HOOKS
    if (!error) error = mapped_file_test_backup_dir_sync();
#endif
    if (!error) error = sync_file(dir_fd);
    if (close(dir_fd) && !error) error = native_error();
    return error;
}

static bool atomic_supported(unsigned width)
{
    return width == 4 ? __atomic_always_lock_free(4, nullptr) : __atomic_always_lock_free(8, nullptr);
}

static void atomic_native(entry *e, size_t at, unsigned width, const void *src, size_t n)
{
    // Mapping bases are page-aligned. Round the file offset down to a word boundary.
    void *p = e->bytes + (at - at % width);
#ifdef MAPPED_FILE_TEST_HOOKS
    mapped_file_test_edit_access(false);
#endif
    // The exclusive writer scope synchronizes file access. The mapped store
    // only needs to replace one word atomically, even when that store faults.
    if (width == 4) {
        uint32_t word = __atomic_load_n((uint32_t *)p, __ATOMIC_RELAXED);
        memcpy((uint8_t *)&word + at % width, src, n);
        mark_atomic_store();
        __atomic_store_n((uint32_t *)p, word, __ATOMIC_RELAXED);
    } else {
        uint64_t word = __atomic_load_n((uint64_t *)p, __ATOMIC_RELAXED);
        memcpy((uint8_t *)&word + at % width, src, n);
        mark_atomic_store();
        __atomic_store_n((uint64_t *)p, word, __ATOMIC_RELAXED);
    }
}

// The handler only reads lock-free atomics. It never needs to initialize TLS,
// including when a thread that has never used a guard receives SIGBUS.
typedef struct {
    _Atomic(pthread_t) owner;
    _Atomic(sigjmp_buf *) env;
    _Atomic(uintptr_t) base, length;
} checkpoint_slot;

enum { checkpoint_capacity = 128 };
static checkpoint_slot slots[checkpoint_capacity];
static pthread_mutex_t checkpoint_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t checkpoint_available = PTHREAD_COND_INITIALIZER;
static thread_local checkpoint_slot *current;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static bool installed;
static pthread_key_t slot_key;

static void release_slot(void *ptr)
{
    checkpoint_slot *slot = ptr;
    pthread_mutex_lock(&checkpoint_mutex);
    atomic_store_explicit(&slot->env, nullptr, memory_order_release);
    atomic_store_explicit(&slot->owner, 0, memory_order_release);
    pthread_cond_signal(&checkpoint_available);
    pthread_mutex_unlock(&checkpoint_mutex);
}

// A thread can exit while it is collecting edits. Drop the uncommitted
// batch and release both locks before returning its checkpoint to the pool.
static void abandon_scope(void *slot)
{
    if (active.file) {
        current = slot;
        uint32_t error = 0;
        owner_end(MAPPED_FILE_UNAVAILABLE, &error);
    } else release_slot(slot);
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
        ((unsigned)action->sa_flags & (unsigned)SA_RESETHAND) != 0 || !atomic_is_lock_free(&android_crash_handler)) {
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
                    siglongjmp(*env, mapped_file_detail_fault_jump);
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
    if (pthread_key_create(&slot_key, abandon_scope) != 0) return;
    installed = sigaction(SIGBUS, &action, nullptr) == 0;
    if (!installed) pthread_key_delete(slot_key);
}

static void publish_range(const entry *e)
{
    atomic_store_explicit(&current->length, 0, memory_order_relaxed);
    atomic_store_explicit(&current->base, e ? (uintptr_t)e->bytes : 0, memory_order_relaxed);
    atomic_store_explicit(&current->length, e ? e->baseline.size : 0, memory_order_release);
}

static void cancel_checkpoint_wait(void *unused)
{
    (void)unused;
    pthread_mutex_unlock(&checkpoint_mutex);
    uint32_t error = 0;
    owner_end(MAPPED_FILE_UNAVAILABLE, &error);
}

static bool reserve_checkpoint(void)
{
    if (pthread_once(&once, install) != 0 || !installed) return false;
    pthread_mutex_lock(&checkpoint_mutex);
    pthread_cleanup_push(cancel_checkpoint_wait, nullptr);
    while (!current) {
        for (size_t i = 0; i < checkpoint_capacity; ++i) {
            if (atomic_load_explicit(&slots[i].owner, memory_order_relaxed)) continue;
            current = &slots[i];
            atomic_store_explicit(&current->owner, pthread_self(), memory_order_release);
            break;
        }
        if (!current && pthread_cond_wait(&checkpoint_available, &checkpoint_mutex) != 0) {
            break;
        }
    }
    pthread_cleanup_pop(0);
    pthread_mutex_unlock(&checkpoint_mutex);
    if (!current) return false;
    if (pthread_setspecific(slot_key, current) != 0) {
        release_slot(current);
        current = nullptr;
        return false;
    }
    return true;
}

static bool owner_arm(void *env)
{
    publish_range(active.file);
    atomic_store_explicit(&current->env, env, memory_order_release);
    return true;
}

static void disarm_native(void)
{
    if (!current) return;
    pthread_setspecific(slot_key, nullptr);
    release_slot(current);
    current = nullptr;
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
static pid_t dispatcher_pid;
static char dispatcher_socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static void unlink_dispatcher_socket(void)
{
    if (dispatcher_pid == getpid()) {
        unlink(dispatcher_socket_path);
        char marker[sizeof dispatcher_socket_path + 5];
        snprintf(marker, sizeof marker, "%s.gen", dispatcher_socket_path);
        unlink(marker);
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

#ifdef __ANDROID__
// PluginHost unlinks its temporary .so after loading it. Keep its file identity
// until election so Bionic can retain this exact image, even after an unlink.
static int dispatcher_image_fd = -1;

__attribute__((constructor)) static void remember_dispatcher_image(void)
{
    Dl_info image;
    if (dladdr(&local_dispatcher, &image) && image.dli_fname) {
        dispatcher_image_fd = open(image.dli_fname, O_RDONLY | O_CLOEXEC);
    }
}

__attribute__((destructor)) static void release_dispatcher_image_fd(void)
{
    if (dispatcher_image_fd >= 0) {
        close(dispatcher_image_fd);
        dispatcher_image_fd = -1;
    }
}
#endif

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
#ifdef __ANDROID__
    if (dispatcher_image_fd >= 0) {
        const android_dlextinfo info = {.flags = ANDROID_DLEXT_USE_LIBRARY_FD, .library_fd = dispatcher_image_fd};
        return android_dlopen_ext(image.dli_fname, RTLD_NOW | RTLD_NOLOAD, &info) != nullptr;
    }
#endif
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

#if defined(__APPLE__)
// Serialize first-use election across separately linked copies. A recorded
// kernel PID version identifies the image that owned this socket before exec.
static int lock_dispatcher_generation(const char *path)
{
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count) != KERN_SUCCESS)
        return -1;
    uint32_t generation = token.val[7];
    char marker[sizeof(dispatcher_socket_path) + 5];
    snprintf(marker, sizeof marker, "%s.gen", path);
    int fd = open(marker, O_RDWR | O_CREAT | O_EXLOCK | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    uint32_t previous;
    ssize_t n = pread(fd, &previous, sizeof previous, 0);
    if (n != 0 && n != sizeof previous) goto failed;
    if (n == sizeof previous && previous != generation && unlink(path) && errno != ENOENT)
        goto failed;
    if (pwrite(fd, &generation, sizeof generation, 0) != sizeof generation) goto failed;
    return fd;
failed:
    close(fd);
    return -1;
}
#endif

static const mapped_dispatcher *elect_dispatcher(const struct sockaddr_un *address, socklen_t length)
{
    // bind elects one owner. Retry only during the interval between bind and
    // listen, when the address exists but connections are still refused.
    for (unsigned attempt = 0; attempt < dispatcher_start_attempts; ++attempt) {
        const int connection = dispatcher_socket();
        if (connection < 0) {
            return nullptr;
        }
        if (connect(connection, (const struct sockaddr *)address, length) == 0) {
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
        const int bound = bind(listener, (const struct sockaddr *)address, length);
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
            memcpy(dispatcher_socket_path, address->sun_path, sizeof(dispatcher_socket_path));
            dispatcher_pid = getpid();
            atexit(unlink_dispatcher_socket);
#endif
            return &local_dispatcher;
        }
        close(listener);
#if defined(__APPLE__)
        unlink(address->sun_path);
#endif
        return nullptr;
    }
    return nullptr;
}

static const mapped_dispatcher *discover_dispatcher(void)
{
    struct sockaddr_un address = {};
    socklen_t length = dispatcher_address(&address);
    if (!length) return nullptr;
#if defined(__APPLE__)
    int marker = lock_dispatcher_generation(address.sun_path);
    if (marker < 0) return nullptr;
#endif
    const mapped_dispatcher *result = elect_dispatcher(&address, length);
#if defined(__APPLE__)
    close(marker);
#endif
    return result;
}

static const mapped_dispatcher *get_dispatcher(void)
{
    const mapped_dispatcher *result = atomic_load_explicit(&cached_dispatcher, memory_order_acquire);
    if (!result) {
#ifndef __ANDROID__
        int previous;
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous);
#endif
        pthread_mutex_lock(&discovery_mutex);
        result = atomic_load_explicit(&cached_dispatcher, memory_order_relaxed);
        if (!result) {
            result = compatible(discover_dispatcher());
#ifdef __ANDROID__
            if (result) release_dispatcher_image_fd();
#endif
            atomic_store_explicit(&cached_dispatcher, result, memory_order_release);
        }
        pthread_mutex_unlock(&discovery_mutex);
#ifndef __ANDROID__
        pthread_setcancelstate(previous, nullptr);
#endif
    }
    return result;
}
#endif
