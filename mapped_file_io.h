#ifndef MAPPED_FILE_SCOPE_IO_H
#define MAPPED_FILE_SCOPE_IO_H

#include <stddef.h>
#include <stdint.h>

// For IO_ERROR, read errno (POSIX) or GetLastError() (Windows) immediately.
// PARTIAL_WRITE and WRITE_UNCONFIRMED also preserve a native error when an OS call failed.
typedef enum {
    // The operation completed successfully.
    MAPPED_FILE_OK = 0,
    // A file or system operation failed.
    MAPPED_FILE_IO_ERROR ,
    // A guarded access to the mapping faulted.
    MAPPED_FILE_FAULT,
    // This thread already holds a scope, even if it is for another file.
    MAPPED_FILE_NESTED,
    // The dispatcher, fault guard, or required write scope was unavailable.
    MAPPED_FILE_UNAVAILABLE,
    // Validation detected a change in file identity, size, or modification time.
    MAPPED_FILE_CHANGED,
    // An argument or byte range is invalid.
    MAPPED_FILE_INVALID_ARGUMENT,
    // The platform lacks a supported atomic store width for this patch.
    MAPPED_FILE_UNSUPPORTED,
    // The atomic store may have happened, but its completion is unconfirmed.
    MAPPED_FILE_WRITE_UNCONFIRMED,
    // An ordinary write failed after an edit may have changed the original.
    MAPPED_FILE_PARTIAL_WRITE
} mapped_file_status;

// Read example (inside a function returning mapped_file_status)
//     uint8_t first;
//     mapped_file_status status;
//     MAPPED_FILE_READ(path, bytes, size, 1, status) {
//         first = size ? bytes[0] : 0;
//     } ON_ERROR {
//         first = 0;
//     }
//     if (status == MAPPED_FILE_OK) *out = first;
//     return status;
//
// The hook runs after release on every failed attempt, including entry failure.
// Success skips it. Falling through retries eligible faults within the budget.
// The output is assigned after each completed attempt, before any error hook.
// On fallthrough from the hook, its enclosing scope restores its own status.
//
// Arguments and mapped bytes
// MAPPED_FILE_READ(path, bytes_name, size_name, max_retries, status)
// MAPPED_FILE_WRITE(path, bytes_name, size_name, max_retries, status[, backup_path])
// Keep the path valid for all attempts. Both macros declare a const uint8_t *
// and a size_t byte count inside the body. An empty file gives nullptr and zero.
// Use the tracked edit functions below. WRITE updates both variables on resize.
// Copies of the pointer, including interior pointers, expire on resize. If
// remapping fails, WRITE clears both variables and the hook receives the error status.
//
// Validation and scope exit
// A cached read can see the old mapping after path replacement. Exit checks
// file identity and size. Reads also check modification time. Modified writes
// flush before validation and release. Publish tentative results only after
// successful exit, as in the example. Use braces around an enclosing conditional.
// EXIT(error) exits the guarded body. RETRY(error) also requests a fresh attempt if safe.
// Both take a non-OK status and run ON_ERROR after finalization. At the top
// level of the body, break finishes normally. Do not return or goto out of the
// body. On Windows, invoke EXIT and RETRY outside any additional SEH __try
// inside the body. Inspect status or jump to caller cleanup after the scope.
//
// Faults and retries
// A nonnegative max_retries (zero disables retries) allows that many immediate retries
// after a replay-safe mapped-page fault or explicit retry request. A write that may have changed the
// file cannot replay. Reset or overwrite tentative output on each attempt.
// Own buffers and locks outside the body. A fault skips intervening frames,
// so the body and its helpers must allow recovery without local cleanup.
// Do not longjmp out. On POSIX, automatic locals changed after sigsetjmp need
// volatile if read after a fault, EXIT, or RETRY before reassignment.
//
// Write backups
// A backup path creates a flushed pre-edit copy before body entry. Relative
// paths resolve beside the source. Existing backups are never overwritten.
// A null path skips the backup. Interrupted or failed copies may leave an
// incomplete backup. Keep external writers away from both files. Retries
// reuse the original backup record.
//
// Concurrency and process lifetime
// Each file identity admits multiple readers or one writer within the process.
// Queued writers block new readers. Scopes cannot nest on one thread. POSIX
// has 128 checkpoint slots. Entry waits when all are armed. Both normal
// release and fault recovery return the slot for use by another thread.
// Embedded copies share one process-lifetime owner. First use must be outside
// loader callbacks. In a multithreaded POSIX fork child, use only after exec.

// Write edits
// Edits use byte offsets in the current file, including earlier edits in this
// write scope. The first edit error carries through scope exit and skips later edits.
// Earlier edits can remain visible. A failed insert or erase can itself leave
// a changed file size or shifted bytes. A nonzero copy requires count readable
// bytes at source. A zero count does nothing if the offset is valid.
// Replace count existing bytes starting at offset, preserving the file size.
mapped_file_status mapped_file_overwrite(size_t offset, const void *source, size_t count);
// Insert count bytes before offset, shifting the tail. offset == size appends.
mapped_file_status mapped_file_insert(size_t offset, const void *source, size_t count);
// Remove count existing bytes starting at offset, shifting the tail down.
mapped_file_status mapped_file_erase(size_t offset, size_t count);
// Standalone operation outside any scope. A nonempty patch requires count
// readable bytes at source and must fit within one naturally aligned 4- or
// 8-byte word wholly inside the file. Coordinate all writers to that word:
// the store can overwrite a concurrent external change to neighboring bytes.
// OK confirms the word store, synchronous flush, and final identity and size
// checks. WRITE_UNCONFIRMED means the store may have happened. Every other
// failure precedes the store. A zero count skips file access.
mapped_file_status mapped_file_atomic_overwrite(const char *path, uint64_t offset,
                                               const void *source, size_t count);

// Private scope plumbing. The immutable lease is safe across siglongjmp.
// Mutable recovery and edit state belong to the owner's calling thread.
typedef struct {
    uint64_t id[3];
    size_t size;
    int64_t seconds;
    uint32_t fraction;
} mapped_file_detail_metadata;
typedef struct {
    const char *path;
    bool complete;
    mapped_file_detail_metadata original, copy;
} mapped_file_detail_backup;

typedef struct {
    const char *path;
    size_t remaining;
    const char *backup_path;
} mapped_file_detail_args;

typedef enum {
    mapped_file_detail_attempt,
    mapped_file_detail_report,
    mapped_file_detail_finished
} mapped_file_detail_phase;

typedef struct {
    mapped_file_detail_args args;
    mapped_file_detail_backup backup;
    mapped_file_status status;
    uint32_t native_error;
    mapped_file_status *output;
    mapped_file_detail_phase phase;
    bool retry;
} mapped_file_detail_scope;

typedef struct {
    const void *owner;
    const uint8_t *bytes;
    size_t length;
    mapped_file_detail_scope *scope;
} mapped_file_detail_lease;

mapped_file_detail_lease mapped_file_detail_begin(mapped_file_detail_scope *, bool write);
void mapped_file_detail_bind_write(const mapped_file_detail_lease *, const uint8_t **, size_t *);
// On POSIX these values must survive a deliberate jump to the checkpoint.
typedef struct {
    mapped_file_status status;
    uint32_t native_error;
    bool retry;
} mapped_file_detail_request;

void mapped_file_detail_request_exit(volatile mapped_file_detail_request *, mapped_file_status, bool retry);
void mapped_file_detail_end(mapped_file_detail_lease *, const volatile mapped_file_detail_request *);
void mapped_file_detail_advance(mapped_file_detail_scope *);

#if defined(_WIN32)
#include <excpt.h>
int mapped_file_detail_filter(const mapped_file_detail_lease *, const void *);
#define MAPPED_FILE_DETAIL_TRANSFER __leave
#define MAPPED_FILE_DETAIL_TRY __try { __try {
#define MAPPED_FILE_DETAIL_END \
    } __except (mapped_file_detail_filter(&mfio_lease, GetExceptionInformation())) { \
        mfio_scope.status = MAPPED_FILE_FAULT; \
    } } __finally { mapped_file_detail_end(&mfio_lease, &mfio_request); }
#else
#include <setjmp.h>
// SIGBUS must be unblocked. Installation requires the default disposition
// or, on 64-bit Android, a recognized system crash handler for forwarding.
bool mapped_file_detail_arm(const mapped_file_detail_lease *, sigjmp_buf *);
mapped_file_status mapped_file_detail_recover(const mapped_file_detail_lease *);
#include <pthread.h>
void mapped_file_detail_cancel(void *);

enum { mapped_file_detail_fault_jump = 1, mapped_file_detail_exit_jump = 2 };
#define MAPPED_FILE_DETAIL_TRANSFER siglongjmp(mfio_env, mapped_file_detail_exit_jump)
#define MAPPED_FILE_DETAIL_TRY \
    pthread_cleanup_push(mapped_file_detail_cancel, &mfio_lease); \
    sigjmp_buf mfio_env; \
    switch (sigsetjmp(mfio_env, 0)) { \
    case mapped_file_detail_fault_jump: \
        mfio_scope.status = mapped_file_detail_recover(&mfio_lease); \
        break; \
    case mapped_file_detail_exit_jump: break; \
    default: \
        if (!mapped_file_detail_arm(&mfio_lease, &mfio_env)) { \
            mfio_scope.status = MAPPED_FILE_UNAVAILABLE; \
        } else {
#define MAPPED_FILE_DETAIL_END \
        } } pthread_cleanup_pop(0); mapped_file_detail_end(&mfio_lease, &mfio_request);
#endif

// Each attempt owns one lease. Its cleanup runs before advancing to the hook.
#define MAPPED_FILE_DETAIL_BEGIN(source, write, retries, result, ...) \
    for (mapped_file_detail_scope mfio_scope = {.args = {(source), (retries), __VA_ARGS__}, .output = &(result)}; \
         mfio_scope.phase != mapped_file_detail_finished; mapped_file_detail_advance(&mfio_scope)) \
        if (mfio_scope.phase == mapped_file_detail_attempt) { \
            mapped_file_detail_lease mfio_lease = \
                mapped_file_detail_begin(&mfio_scope, write); \
            if (mfio_lease.owner) { \
                volatile mapped_file_detail_request mfio_request = {}; \
                MAPPED_FILE_DETAIL_TRY

#define MAPPED_FILE_READ(path, bytes_name, size_name, retries, result) \
    MAPPED_FILE_DETAIL_BEGIN(path, false, retries, result, nullptr) \
    [[maybe_unused]] const uint8_t *const bytes_name = mfio_lease.bytes; \
    [[maybe_unused]] const size_t size_name = mfio_lease.length; \
    do

#define MAPPED_FILE_WRITE(path, bytes_name, size_name, retries, result, ...) \
    MAPPED_FILE_DETAIL_BEGIN(path, true, retries, result, __VA_ARGS__) \
    const uint8_t *bytes_name = mfio_lease.bytes; \
    size_t size_name = mfio_lease.length; \
    mapped_file_detail_bind_write(&mfio_lease, &bytes_name, &size_name); \
    do

#define MAPPED_FILE_DETAIL_EXIT(reason, again) do { \
    mapped_file_detail_request_exit(&mfio_request, (reason), (again)); \
    MAPPED_FILE_DETAIL_TRANSFER; \
} while (false)

#define EXIT(reason) MAPPED_FILE_DETAIL_EXIT(reason, false)
#define RETRY(reason) MAPPED_FILE_DETAIL_EXIT(reason, true)

#define ON_ERROR \
                while (false); MAPPED_FILE_DETAIL_END \
            } \
        } else

#endif
