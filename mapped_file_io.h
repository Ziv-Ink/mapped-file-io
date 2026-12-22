#ifndef MAPPED_FILE_IO_H
#define MAPPED_FILE_IO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <assert.h>
#include <stdbool.h>
#include <stdalign.h>
#endif

typedef enum {
    MAPPED_FILE_OK = 0,
    MAPPED_FILE_IO_ERROR,
    MAPPED_FILE_FAULT,
    MAPPED_FILE_NESTED,
    MAPPED_FILE_CHANGED,
    MAPPED_FILE_INVALID_ARGUMENT,
    MAPPED_FILE_UNSUPPORTED,
    // Source mutation or its confirmation is uncertain. Inspect before refresh.
    MAPPED_FILE_WRITE_UNCONFIRMED,
    // Some intended source work completed and some remains. Inspect before refresh.
    MAPPED_FILE_PARTIAL_WRITE,
    MAPPED_FILE_REPLACED,
    MAPPED_FILE_INVALID_STATE,
    MAPPED_FILE_OUT_OF_MEMORY,
    MAPPED_FILE_BACKUP_FAILED,
    MAPPED_FILE_GUARD_FAILED,
    // Close could not verify, remove or release the backup. Check the backup path.
    MAPPED_FILE_BACKUP_CLEANUP_FAILED,
    // Source write confirmed. A mapping, data lock or signal guard could not
    // be released. Never replay the write. Refresh if the object requires it.
    MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED
} mapped_file_status;

typedef struct mapped_file mapped_file;

// Initialize with {0} for automatic release or {.reuse = true} to retain
// capacity across executions. These owning objects cannot be copied.
struct mapped_batch_arena;
typedef struct {
    struct mapped_batch_arena *private_arena;
    mapped_file_status private_status;
    bool reuse;
} mapped_read_batch;

typedef struct {
    struct mapped_batch_arena *private_arena;
    mapped_file_status private_status;
    bool reuse;
} mapped_edit_batch;

// Configure each POSIX copy before execution. All cooperating copies must
// use the same absolute path in a stable private directory. Reserve the
// path and inode for the executor until every cooperating copy shuts down.
// Use single-instance mode only when this is the sole copy in the process.
// Windows uses native SEH and accepts either mode without configuration.
// A mode or path change requires shutdown. Do not enter from loader
// callbacks. After fork, exec before using the library.
mapped_file_status mapped_file_executor_set_lock_path(const char *path);
mapped_file_status mapped_file_executor_set_single_instance(void);
// Quiesce callers first. Join idle workers and reset executor configuration.
// Call before unloading an image with live workers.
mapped_file_status mapped_file_executor_shutdown(void);

// Pass nullptr for a read-only handle. Nonempty edits and atomic overwrites
// then return MAPPED_FILE_INVALID_STATE, even after refresh. For writes,
// supply a nonempty backup path. Relative paths resolve beside the source.
// The file owns its paths. Reads map lazily and leave the backup alone.
mapped_file_status mapped_file_open(mapped_file **out, const char *path,
                                    const char *backup_path);
// Explicitly accept the current source identity and version after inspection.
// Refresh refuses a source name that also refers to the owned backup.
// The next nonempty edit rebuilds a healthy backup even if metadata matches.
// A failed staging session requires closing and reopening after recovery.
mapped_file_status mapped_file_refresh(mapped_file *file);
// Quiesce all users before closing. A true delete_backup removes only the
// healthy, verified backup owned by this object when the source name can
// be verified and refers to a different file. The object is consumed
// even on cleanup error. A failed staging session leaves its backup in place.
mapped_file_status mapped_file_close(mapped_file *file, bool delete_backup);

// The borrowed, read-only mapping expires on return. A fault may abandon the callback
// and its helpers immediately. Keep locks, ownership and cleanup outside
// mapped accesses. Do not wait on other jobs, change signal masks or
// cancellation state, exit the thread, jump out or enter the executor.
// Reset tentative outputs on each invocation and discard them if execution
// fails. With retries enabled, external effects must be safe to repeat.
// Only the executor reports guard, backup and write failures.
typedef mapped_file_status (*mapped_read_callback)(
    const uint8_t *data, size_t size, const void *args);

// Optional. Reserve additional callbacks and the sum of their argument
// record sizes in bytes, with no padding between records. No callbacks
// are submitted. Errors latch like submission errors.
mapped_file_status mapped_read_batch_reserve(mapped_read_batch *batch,
    size_t jobs, size_t arg_bytes);

// Argument bytes are copied. Pointer targets remain borrowed through
// execution. Pass nullptr and 0 for a callback without arguments.
// The callback receives potentially unaligned bytes. For typed access,
// use memcpy into a local object. Never cast args to a typed record pointer.
mapped_file_status mapped_read_batch_add_raw(mapped_read_batch *batch,
    mapped_read_callback invoke, const void *args, size_t arg_bytes);
size_t mapped_read_batch_size(const mapped_read_batch *batch);
void mapped_read_batch_clear(mapped_read_batch *batch);
void mapped_read_batch_free(mapped_read_batch *batch);

// Optional. Reserve space for additional edits and their total payload bytes.
// Erases have no payload. Errors latch just like submission errors.
mapped_file_status mapped_edit_batch_reserve(mapped_edit_batch *batch,
    size_t edits, size_t payload_bytes);

// Edit offsets refer to the original file. Inserts keep submission order.
// Erases affect original bytes only. Later overwrites win on surviving bytes.
// The batch copies submitted payload bytes.
mapped_file_status mapped_edit_batch_add_overwrite(mapped_edit_batch *batch,
    uint64_t offset, const void *source, size_t count);
mapped_file_status mapped_edit_batch_add_insert(mapped_edit_batch *batch,
    uint64_t offset, const void *source, size_t count);
mapped_file_status mapped_edit_batch_add_erase(mapped_edit_batch *batch,
    uint64_t offset, size_t count);
size_t mapped_edit_batch_size(const mapped_edit_batch *batch);
void mapped_edit_batch_clear(mapped_edit_batch *batch);
void mapped_edit_batch_free(mapped_edit_batch *batch);

// Adds latch the first error and prevent execution of all queued jobs.
// Clear and execution (including failure) reset the job count and error.
// Clear always keeps storage. Execution keeps it only when reuse is true.
// Call the matching batch_free once when done with a reusable or unsubmitted
// batch. It releases storage and resets the entire batch, including reuse.
// Do not access a batch during execution or use objects across library copies.
// Read retries replay the whole batch after a mapped fault or same-file
// metadata change. thread_count is a positive maximum including the caller.
// Use at most one participant per job. The pool grows on demand and keeps
// idle workers until shutdown. Failed growth runs no callbacks.
mapped_file_status mapped_file_execute_read_batch(mapped_file *file,
    mapped_read_batch *batch, size_t max_retries, size_t thread_count);
// The first valid nonempty edit replaces an eligible existing backup or
// creates a new one. Move any backup you want to keep before this edit.
// A retained backup contains the staged post-edit image. The executor
// confirms it before publishing the source. The caller may share disjoint copies
// with the executor pool. Writes never replay. Recompute offsets after explicit refresh of a stale source.
mapped_file_status mapped_file_execute_edit_batch(mapped_file *file,
    mapped_edit_batch *batch);
// A nonempty overwrite must fit one supported aligned 4- or 8-byte word
// wholly inside the file. It atomically stores that word in the backup
// and confirms the backup before the atomic source store. Read errno or GetLastError after a native failure.
mapped_file_status mapped_file_execute_atomic_overwrite(mapped_file *file,
    uint64_t offset, const void *source, size_t count);

// Define at file scope after the callback declaration. List up to sixteen
// (type, name) pairs after the callback name. Use typedefs for complex types.
// The callback's first two parameters are const uint8_t * and size_t. An
// empty file supplies nullptr and 0. Submission evaluates each value once.
#define MAPPED_READ_DETAIL_FIELD(t, n) t n;
#define MAPPED_READ_DETAIL_PARAM(t, n) , t n
#define MAPPED_READ_DETAIL_TYPE(t, n) , t
#define MAPPED_READ_DETAIL_INIT(t, n) .n = n,
#define MAPPED_READ_DETAIL_ARG(t, n) , mapped_read_private_args.n
#define MAPPED_READ_DETAIL_APPLY(op, ...) __VA_OPT__(op __VA_ARGS__)
#define MAPPED_READ_DETAIL_EACH(op, ...) \
    MAPPED_READ_DETAIL_PAIRS(op, __VA_ARGS__, , , , , , , , , , , , , , , , , )
#define MAPPED_READ_DETAIL_PAIRS(op, a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p, ...) \
    MAPPED_READ_DETAIL_APPLY(op, a) MAPPED_READ_DETAIL_APPLY(op, b) \
    MAPPED_READ_DETAIL_APPLY(op, c) MAPPED_READ_DETAIL_APPLY(op, d) \
    MAPPED_READ_DETAIL_APPLY(op, e) MAPPED_READ_DETAIL_APPLY(op, f) \
    MAPPED_READ_DETAIL_APPLY(op, g) MAPPED_READ_DETAIL_APPLY(op, h) \
    MAPPED_READ_DETAIL_APPLY(op, i) MAPPED_READ_DETAIL_APPLY(op, j) \
    MAPPED_READ_DETAIL_APPLY(op, k) MAPPED_READ_DETAIL_APPLY(op, l) \
    MAPPED_READ_DETAIL_APPLY(op, m) MAPPED_READ_DETAIL_APPLY(op, n) \
    MAPPED_READ_DETAIL_APPLY(op, o) MAPPED_READ_DETAIL_APPLY(op, p)
#define MAPPED_READ_DETAIL_LIMIT(a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p,q,r, ...) \
    static_assert(sizeof(#r) == 1, "too many callback arguments")
#define MAPPED_READ_DETAIL_FIRST(first, ...) first
// Select using the same nonempty pairs that supply the callback arguments.
#define MAPPED_READ_DETAIL_MARK(t, n) 1
#define MAPPED_READ_DETAIL_SELECT(...) \
    MAPPED_READ_DETAIL_FIRST(__VA_OPT__(MAPPED_READ_DETAIL_TYPED,) MAPPED_READ_DETAIL_EMPTY, )
// Keep padding beyond a lone comma when clang-cl forwards an empty list.
#define MAPPED_READ_DEFINE_CALLBACK(...) MAPPED_READ_DETAIL_DEFINE(__VA_ARGS__, , , )
#define MAPPED_READ_DETAIL_DEFINE(fn, ...) \
    MAPPED_READ_DETAIL_LIMIT(fn, __VA_ARGS__, , , , , , , , , , , , , , , , , ); \
    MAPPED_READ_DETAIL_SELECT(MAPPED_READ_DETAIL_EACH(MAPPED_READ_DETAIL_MARK, __VA_ARGS__))(fn, __VA_ARGS__) \
    static_assert(_Generic(&(fn), mapped_file_status (*)(const uint8_t *, \
        size_t MAPPED_READ_DETAIL_EACH(MAPPED_READ_DETAIL_TYPE, __VA_ARGS__)): 1, \
        default: 0), "wrong callback signature")
#define MAPPED_READ_DETAIL_EMPTY(fn, ...) \
    static mapped_file_status mapped_read_invoke_##fn( \
        const uint8_t *mapped_read_private_data, size_t mapped_read_private_size, \
        const void *mapped_read_private_source) \
    { \
        (void)mapped_read_private_source; \
        return (fn)(mapped_read_private_data, mapped_read_private_size); \
    } \
    static inline mapped_file_status mapped_read_add_##fn(mapped_read_batch *mapped_read_private_batch) \
    { \
        return mapped_read_batch_add_raw(mapped_read_private_batch, mapped_read_invoke_##fn, nullptr, 0); \
    }
#define MAPPED_READ_DETAIL_TYPED(fn, ...) \
    typedef struct { MAPPED_READ_DETAIL_EACH(MAPPED_READ_DETAIL_FIELD, __VA_ARGS__) } mapped_read_args_##fn; \
    static mapped_file_status mapped_read_invoke_##fn( \
        const uint8_t *mapped_read_private_data, size_t mapped_read_private_size, \
        const void *mapped_read_private_source) \
    { \
        mapped_read_args_##fn mapped_read_private_args; \
        memcpy(&mapped_read_private_args, mapped_read_private_source, sizeof mapped_read_private_args); \
        return (fn)(mapped_read_private_data, mapped_read_private_size \
            MAPPED_READ_DETAIL_EACH(MAPPED_READ_DETAIL_ARG, __VA_ARGS__)); \
    } \
    static inline mapped_file_status mapped_read_add_##fn( \
        mapped_read_batch *mapped_read_private_batch \
        MAPPED_READ_DETAIL_EACH(MAPPED_READ_DETAIL_PARAM, __VA_ARGS__)) \
    { \
        const mapped_read_args_##fn mapped_read_private_args = { \
            MAPPED_READ_DETAIL_EACH(MAPPED_READ_DETAIL_INIT, __VA_ARGS__) \
        }; \
        return mapped_read_batch_add_raw(mapped_read_private_batch, mapped_read_invoke_##fn, \
            &mapped_read_private_args, sizeof mapped_read_private_args); \
    }
// An explicit empty argument also works with Clang's earlier C23 mode.
#define MAPPED_READ_DETAIL_ADD_ARGS(all, batch, fn, ...) \
    MAPPED_READ_DETAIL_FIRST(__VA_OPT__(all,) (batch, fn,), )
#define MAPPED_READ_DETAIL_EXPAND_ADD(args) MAPPED_READ_DETAIL_ADD args
#define MAPPED_READ_DETAIL_ADD(batch, fn, ...) mapped_read_add_##fn(batch __VA_OPT__(, __VA_ARGS__))
#define MAPPED_READ_BATCH_ADD_CALLBACK(...) \
    MAPPED_READ_DETAIL_EXPAND_ADD(MAPPED_READ_DETAIL_ADD_ARGS((__VA_ARGS__), __VA_ARGS__, ))

#endif
