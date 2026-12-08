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

typedef int (*mapped_read_callback)(const uint8_t *data, size_t size, void *args);

// Copies in the same process join a dispatcher on first use. Its code and
// state remain resident until process exit. Call outside loader callbacks
// and after exec when starting a child of a multithreaded process.

// mapped_read calls your callback on the same thread before it returns.
// The callback gets the file bytes and the byte count.
// Use the byte pointer only inside the callback. An empty file gives you
// a null pointer and a byte count of 0.
//
// Use args to pass extra inputs to the callback or get results back from it.
// For example, pass &result to let the callback write to result. To pass
// several inputs or results, put them in a struct and pass its address.
// mapped_read gives the callback the same pointer as its third argument.
// Inside the callback, assign args to a pointer of the original type
// before using it. Keep the variable or struct alive until mapped_read
// returns. Pass nullptr if the callback needs no extra inputs or outputs.
//
// Return 0 from the callback for success, or a positive code of your own.
// If mapped_read returns a negative error, discard the callback's output.
// On POSIX, keep SIGBUS unblocked on the calling thread and leave the
// library's SIGBUS handler installed.
int mapped_read(const char *path, mapped_read_callback callback, void *args);

// Call mapped_write_begin before editing. Each thread can have one session.
// All offsets and sizes are in bytes. Use mapped_write to overwrite,
// mapped_insert to add bytes, or mapped_erase to remove them.
//
// Each edit changes the file right away. After the first error, later edits
// return that error. If the path now points to a different file or is gone,
// a nonempty edit returns MAPPED_ERR_FILE_CHANGED before writing.
//
// If begin succeeds, always call mapped_write_end on the same thread,
// even if an edit failed. It flushes the changes and releases the locks.
int mapped_write_begin(const char *path);
int mapped_write(int64_t offset, const uint8_t *data, size_t size);
int mapped_insert(int64_t offset, const uint8_t *data, size_t size);
int mapped_erase(int64_t offset, size_t size);
int mapped_write_end(void);

// Use mapped_atomic_write for a single edit outside a write session.
// The bytes must fit inside one aligned 4-byte or 8-byte word.
// It checks the path before writing and flushes the change before returning
// success. Near the end of the file, it can extend the file to fit that word.
int mapped_atomic_write(const char *path, int64_t offset, const uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
