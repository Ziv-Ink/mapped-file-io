#ifndef MAPPED_FILE_IO_H
#define MAPPED_FILE_IO_H

#include <stddef.h>
#include <stdint.h>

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

/* Return zero or a positive callback status. The view is borrowed for this
 * callback on this thread. An empty file supplies NULL and zero. */
typedef int (*mapped_read_callback)(const uint8_t *data, size_t size, void *args);

/* Copies in the same process join a dispatcher on first use. Its code and
 * state remain resident until process exit. Call outside loader callbacks
 * and after exec when starting a child of a multithreaded process. */

/* Discard callback output on a library error. On POSIX the host must leave
 * SIGBUS available and leave the dispatcher's handler in place after use. */
int mapped_read(const char *path, mapped_read_callback callback, void *args);

/* One write session per thread. Edits apply immediately and the first error
 * stops further edits. End every successful begin on the same thread to flush
 * changes and release the locks, including after an edit error. A nonempty
 * edit returns MAPPED_ERR_FILE_CHANGED before modifying bytes if the path no
 * longer names the opened file. Earlier edits still apply to that file. */
int mapped_write_begin(const char *path);
int mapped_write(int64_t offset, const uint8_t *data, size_t size);
int mapped_insert(int64_t offset, const uint8_t *data, size_t size);
int mapped_erase(int64_t offset, size_t size);
int mapped_write_end(void);

/* A separate, individually flushed operation with the same pre-edit check. */
int mapped_atomic_write(const char *path, int64_t offset, const uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
