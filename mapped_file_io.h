// MAPPED_READ_SCOPE(path, status) { ... } holds a shared lock while the
// block gets a read-only pointer, mapped_data, and a byte count, mapped_size.
// An empty file gives NULL and zero. A mapping fault sets an error in status.
// Use copied outputs only on MAPPED_OK. On Windows, pass the block as the
// third macro argument.
//
// MAPPED_WRITE_SCOPE(path, status) { ... } holds an exclusive lock. Use
// mapped_write(), mapped_insert(), and mapped_erase() inside the block. Edits
// apply immediately. The scope flushes pending changes and releases the lock.
// Both scopes store a mapped_status after setup fails or cleanup finishes.
// Let the block finish before returning or jumping away so cleanup can run.
//
// Call mapped_atomic_write() outside either scope for a single overwrite
// within one aligned 4- or 8-byte word. It takes its own exclusive lock,
// flushes the change, and releases the lock before returning.

#ifndef MAPPED_FILE_IO_H
#define MAPPED_FILE_IO_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#include <excpt.h>
#else
#include <setjmp.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MAPPED_OK = 0,
    MAPPED_ERR_INVALID_ARGUMENT = -1,
    MAPPED_ERR_OPEN = -2,
    MAPPED_ERR_LOCK = -3,
    MAPPED_ERR_MAP = -4,
    MAPPED_ERR_CAPACITY = -5,
    MAPPED_ERR_PROTECTION = -6,
    MAPPED_ERR_REENTRANT = -7,
    MAPPED_ERR_UNSUPPORTED = -8,
    MAPPED_ERR_IO = -9,
    MAPPED_ERR_MAPPING_FAULT = -10,
    MAPPED_ERR_VIEW_INVALIDATED = -11,
    MAPPED_ERR_WRITE_INCOMPLETE = -12,
    MAPPED_ERR_FLUSH_FAILED = -13,
    MAPPED_ERR_WRITE_UNCONFIRMED = -14,
    MAPPED_ERR_NO_WRITE_SESSION = -15,
    MAPPED_ERR_FILE_CHANGED = -16
} mapped_status;

typedef struct {
    const uint8_t *data;
    size_t size;
#if !defined(_WIN32)
    sigjmp_buf jump;
#endif
} mapped_read_checkpoint;

typedef struct {
    mapped_read_checkpoint checkpoint;
    void *file;
#if defined(_WIN32)
    void *lease;
#else
    int lease;
#endif
    int guard;
    mapped_status *output;
    mapped_status result;
} mapped_read_scope_state;

mapped_read_scope_state *mapped_read_scope_enter(const char *path, mapped_status *status,
                                                mapped_read_scope_state *scope);
void mapped_read_scope_leave(mapped_read_scope_state *scope);
#if defined(_WIN32)
struct _EXCEPTION_POINTERS;
int mapped_read_scope_filter(const struct _EXCEPTION_POINTERS *exception,
                             const mapped_read_scope_state *scope);
#else
const uint8_t *mapped_read_scope_arm(mapped_read_scope_state *scope);
#endif

#if defined(_WIN32)
#define MAPPED_READ_SCOPE(path, status, ...) \
    MAPPED_READ_SCOPE_DETAIL(mapped_read_scope_enter, mapped_read_scope_leave, \
                             mapped_read_scope_filter, path, status, __VA_ARGS__)

#define MAPPED_READ_SCOPE_DETAIL(enter, leave, filter, path, status, ...) \
    for (mapped_read_scope_state mapped_scope_, \
         *mapped_once_ = (enter)((path), &(status), &mapped_scope_); \
         mapped_once_; mapped_once_ = NULL) { \
        const uint8_t *mapped_data = mapped_scope_.checkpoint.data; \
        const size_t mapped_size = mapped_scope_.checkpoint.size; \
        (void)mapped_data; \
        (void)mapped_size; \
        __try { \
            __try { \
                for (int mapped_body_ = 1; mapped_body_; mapped_body_ = 0) __VA_ARGS__ \
            } __except ((filter)((const struct _EXCEPTION_POINTERS *)GetExceptionInformation(), \
                                 &mapped_scope_)) { \
                mapped_scope_.result = MAPPED_ERR_MAPPING_FAULT; \
            } \
        } __finally { \
            (leave)(&mapped_scope_); \
        } \
    }
#else
#define MAPPED_READ_SCOPE(path, status) \
    MAPPED_READ_SCOPE_DETAIL(mapped_read_scope_enter, mapped_read_scope_leave, \
                             mapped_read_scope_arm, path, status)

#define MAPPED_READ_SCOPE_DETAIL(enter, leave, arm, path, status) \
    for (mapped_read_scope_state mapped_scope_, \
         *mapped_once_ = (enter)((path), &(status), &mapped_scope_); \
         mapped_once_; (leave)(mapped_once_), mapped_once_ = NULL) \
        switch (sigsetjmp(mapped_scope_.checkpoint.jump, 1)) \
            case 0: \
                for (const uint8_t *mapped_data = (arm)(&mapped_scope_), \
                                   *const *mapped_bytes_ = &mapped_data; \
                     mapped_bytes_; mapped_scope_.result = MAPPED_OK, mapped_bytes_ = NULL) \
                    for (size_t mapped_size = mapped_scope_.checkpoint.size, \
                                *mapped_length_ = &mapped_size; \
                         mapped_length_; mapped_length_ = NULL)
#endif

int mapped_write_begin(const char *path);
int mapped_write(int64_t offset, const uint8_t *data, size_t size);
int mapped_insert(int64_t offset, const uint8_t *data, size_t size);
int mapped_erase(int64_t offset, size_t size);
int mapped_write_end(void);

#define MAPPED_WRITE_SCOPE(path, status) \
    for (mapped_status *mapped_write_status_ = &(status), \
                       *mapped_write_once_ = \
                           (*mapped_write_status_ = (mapped_status)mapped_write_begin(path)) == MAPPED_OK \
                               ? mapped_write_status_ : NULL; \
         mapped_write_once_; \
         *mapped_write_status_ = (mapped_status)mapped_write_end(), mapped_write_once_ = NULL) \
        for (int mapped_write_body_ = 1; mapped_write_body_; mapped_write_body_ = 0)

int mapped_atomic_write(const char *path, int64_t offset, const uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
