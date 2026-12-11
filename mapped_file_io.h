#ifndef MAPPED_FILE_SCOPE_IO_H
#define MAPPED_FILE_SCOPE_IO_H

#include <stddef.h>
#include <stdint.h>

// For IO_ERROR, read errno (POSIX) or GetLastError() (Windows) immediately.
// WRITE_UNCONFIRMED also preserves a native error when an OS call failed.
typedef enum {
    // The operation completed successfully.
    MAPPED_FILE_OK,
    // A file or system operation failed.
    MAPPED_FILE_IO_ERROR,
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
    MAPPED_FILE_WRITE_UNCONFIRMED
} mapped_file_status;

// MAPPED_FILE_READ(path, status) { ... } MAPPED_FILE_END();
// MAPPED_FILE_WRITE(path, status) { ... } MAPPED_FILE_END();
// Either scope accepts an optional third argument, max_retries (nonnegative,
// default 0). A recovered mapping fault can restart the block immediately on
// a fresh acquisition of the path. Writes cannot replay after a potentially
// modifying edit has begun. Keep the path string valid across attempts and
// make other side effects safe to repeat. An older shared owner without
// retry support returns the original fault.
// Both declare status and skip the block if entry fails. Within this process,
// scopes on the same file identity allow concurrent readers or one exclusive
// writer. Once a writer queues, new readers of that file wait while active
// readers finish. Scopes cannot nest on the same thread.
// READ lends const uint8_t *data and size_t size for the block only. An empty
// file gives data == nullptr and size == 0. WRITE enables the edits below.
// A cached read can see the old mapping after path replacement. Publish read
// results only after END reports OK. Keep tentative output local until then.
// Exit checks file identity and size. Reads also check modification time.
// Modified writes flush before validation and release.
// Use braces around an enclosing conditional. Early return releases the scope,
// but evaluates its return value before the final flush and validation. Return
// status after END to report the final outcome.
// Do not longjmp out. A mapping fault skips intervening frames.
// Embedded copies share one process-lifetime owner. First use must be outside
// loader callbacks. In a multithreaded POSIX fork child, use only after exec.
// POSIX keeps one of 32 checkpoint slots per participating thread until thread
// exit. When all slots are held, a new thread gets UNAVAILABLE even if idle
// threads have already left their scopes.
//
// Edits use byte offsets in the current file, including earlier edits in this
// write scope. The first edit error carries through END and skips later edits.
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
    const void *owner;
    const uint8_t *bytes;
    size_t length;
    mapped_file_status *result;
} mapped_file_detail_lease;

mapped_file_detail_lease mapped_file_detail_begin(const char *, bool, mapped_file_status *);
void mapped_file_detail_end(mapped_file_detail_lease *);
bool mapped_file_detail_can_retry(const mapped_file_detail_lease *);

#define MAPPED_FILE_DETAIL_BEGIN(path, result, write, ...) \
    mapped_file_status result; \
    { \
        const char *const mfio_path = (path); \
        size_t mfio_remaining = 0 __VA_OPT__(+ (__VA_ARGS__)); \
        mapped_file_status *const mfio_result = &(result); \
        bool mfio_retry; \
        do { \
            mfio_retry = false; \
            MAPPED_FILE_DETAIL_LEASE mfio_lease = \
                mapped_file_detail_begin(mfio_path, (write), mfio_result); \
            if (mfio_lease.owner) { MAPPED_FILE_DETAIL_TRY

#define MAPPED_FILE_READ(path, result, ...) \
    MAPPED_FILE_DETAIL_BEGIN(path, result, false __VA_OPT__(,) __VA_ARGS__) \
    [[maybe_unused]] const uint8_t *const data = mfio_lease.bytes; \
    [[maybe_unused]] const size_t size = mfio_lease.length; \
    do

#define MAPPED_FILE_WRITE(path, result, ...) \
    MAPPED_FILE_DETAIL_BEGIN(path, result, true __VA_OPT__(,) __VA_ARGS__) do

#define MAPPED_FILE_DETAIL_FAULT(status) \
    *mfio_result = (status); \
    mfio_retry = *mfio_result == MAPPED_FILE_FAULT && mfio_remaining != 0 && \
                 mapped_file_detail_can_retry(&mfio_lease);

#define MAPPED_FILE_DETAIL_FINISH() \
    } while (mfio_retry && *mfio_result == MAPPED_FILE_FAULT && mfio_remaining--); }

#if defined(_WIN32)

#include <excpt.h>
int mapped_file_detail_filter(const mapped_file_detail_lease *, const void *);
#define MAPPED_FILE_DETAIL_LEASE mapped_file_detail_lease
#define MAPPED_FILE_DETAIL_TRY __try { __try {
#define MAPPED_FILE_END()                                                          \
    while (false); } __except (mapped_file_detail_filter(                          \
        &mfio_lease, GetExceptionInformation())) { MAPPED_FILE_DETAIL_FAULT(MAPPED_FILE_FAULT); } \
    } __finally { mapped_file_detail_end(&mfio_lease); } } MAPPED_FILE_DETAIL_FINISH()

#else

#include <setjmp.h>
// SIGBUS must be unblocked. Installation requires the default disposition
// or, on 64-bit Android, a recognized system crash handler for forwarding.
// A fault follows POSIX siglongjmp rules for locals and async-signal safety.
bool mapped_file_detail_arm(const mapped_file_detail_lease *, sigjmp_buf *);
mapped_file_status mapped_file_detail_recover(const mapped_file_detail_lease *);
#define MAPPED_FILE_DETAIL_LEASE                                                   \
    mapped_file_detail_lease __attribute__((cleanup(mapped_file_detail_end)))
#define MAPPED_FILE_DETAIL_TRY                                                     \
    sigjmp_buf mfio_env;                                                           \
    if (sigsetjmp(mfio_env, 0) != 0) {                                             \
        MAPPED_FILE_DETAIL_FAULT(mapped_file_detail_recover(&mfio_lease));                    \
    } else if (!mapped_file_detail_arm(&mfio_lease, &mfio_env)) {                  \
        *mfio_result = MAPPED_FILE_UNAVAILABLE;                                   \
    } else {
#define MAPPED_FILE_END() while (false); } } MAPPED_FILE_DETAIL_FINISH()

#endif
#endif
