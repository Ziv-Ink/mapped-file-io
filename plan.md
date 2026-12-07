# C mapped-file I/O plan

Build a standalone C library with a synchronous, path-based read callback, explicit write sessions, and a separate atomic write. Cache read-only views, allow concurrent readers of the same file, and give writers exclusive access. Use an in-process lock for callers of this library instance and a native file lock for cooperating processes.

Target 64-bit Linux, Android, macOS on Apple Silicon and Intel, and native MSVC Windows. Statically embedded and dynamically linked copies join one dispatcher per process. The pool starts empty and opens files on demand. Callers schedule their own work. A caller blocked on file access sleeps until it can proceed and then runs the operation on the same thread. After a recognized mapped-file fault, retire the view, drain its current users, and let the next admitted read create the replacement.

## Public API

```c
#include <stddef.h>
#include <stdint.h>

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
    MAPPED_ERR_NO_WRITE_SESSION = -15
} mapped_status;

typedef int (*mapped_read_callback)(const uint8_t *data, size_t size, void *args);

int mapped_read(const char *path, mapped_read_callback callback, void *args);

int mapped_write_begin(const char *path);
int mapped_write(int64_t offset, const uint8_t *data, size_t size);
int mapped_insert(int64_t offset, const uint8_t *data, size_t size);
int mapped_erase(int64_t offset, size_t size);
int mapped_write_end(void);

int mapped_atomic_write(const char *path, int64_t offset, const uint8_t *data, size_t size);
```

- `mapped_read()` invokes the callback at most once on the calling thread. It returns the callback's zero or positive status, or a negative library status. The callback receives the cached view length and caller-owned `args`. An empty file supplies a null pointer and zero length. The pointer is borrowed for the invocation.
- Each write function performs one edit and returns `MAPPED_OK` on success or one negative library status. The caller supplies an ordinary readable buffer for the duration of the call. File offsets refer to the file as it exists at the time of that edit.
- Before an edit can affect the file, return the status for the underlying failure category. Once the file may have changed, use the codes below. Return the earliest failure if cleanup also fails. Each call reports its result through the integer return value.
- Application threads, including OpenMP workers, can call these functions directly. For OpenMP reads, each participating worker enters its own protected `mapped_read()` call and accesses the view through that call's callback.

## File identity and locking

1. Resolve the path at entry and key the operation by the underlying regular file. POSIX uses device and inode. Open readers with `O_RDONLY` and writers with `O_RDWR`, combined with `O_CLOEXEC | O_NONBLOCK`, and verify the opened identity with `fstat()`. Windows accepts UTF-8 paths and uses `FILE_ID_INFO` from a native handle. Read calls require read permission. Write calls require the access needed for the edit.
2. Take in-process access for that identity. A per-file mutex and condition variable protect the active reader count, the active writer flag, and the waiting writer count. Readers may enter together while no writer is active or waiting. Once a writer waits, active readers finish and a writer takes exclusive access. Waiting callers sleep and recheck the admission condition after notification. The last active reader and each departing writer notify waiters. Admission order among eligible waiters is unspecified. Aliases and all views of the file share this admission state. Keep it alive while callers hold access or wait for it. Different files can proceed independently.
3. Take the platform file lock. Linux, Android, and macOS use whole-file open-file-description locks, with blocking `F_OFD_SETLKW` acquisition and `F_OFD_SETLK` unlock. Readers sharing a pooled open file description hold the kernel read lock from the first reader through the last reader across all views. Writers use a separately opened lock owner. Windows calls `LockFileEx()` on a reopened operation handle, shared for reads and exclusive for writes, and releases the lock with `UnlockFileEx()`. These locks coordinate callers that use the same native protocol. The OS controls contention between processes.
4. For a read, select and pin the current view, then register protection and run the callback. A busy lock or a replacement in progress makes the calling thread wait before it pins a view or registers a checkpoint. Hold both locks through the read, or through the entire write and flush, including cleanup. Release the platform lock before the in-process lock. If native unlock fails, retire and release the affected lock owner and any cached view that keeps it alive. Apply the write failure rule below if the edit may have changed the file.

## Mapping pool

- Use a fixed pool of ten view slots by default, with at most one live read view per file. Current views, retired views being drained or unmapped, and slots reserved for a mapping in progress count toward the limit. Evict the least recently used idle entry when space is needed. Return a capacity error when all slots are in use.
- Build nonempty cached views with `MAP_SHARED` and `PROT_READ` on POSIX, or `PAGE_READONLY` and `FILE_MAP_READ` on Windows. Obtain the file length when building a view and reject negative lengths or lengths above `PTRDIFF_MAX`. Reuse a healthy view with its original length. POSIX can cache idle views. Windows releases each view after its last user so an idle mapping cannot prevent another process from truncating the file. Windows can cache the file handle.
- Reserve and publish views under the pool mutex so concurrent calls share a single mapping attempt for the identity. Release that mutex before waiting for file access, making mapping system calls, or running a callback.

## Explicit writes

| Function | Effect |
| --- | --- |
| `mapped_write()` | Overwrite starting at the offset. Extend to the end of the payload if needed, with zeroes in any gap before it. Preserve bytes beyond the overwritten range. |
| `mapped_insert()` | Insert at an offset up to and including EOF. Grow the file, copy the suffix into higher offsets from end to beginning, and fill the insertion range. |
| `mapped_erase()` | Remove a range within the file. Copy the suffix into lower offsets from beginning to end, then truncate. |
| `mapped_atomic_write()` | Fit the payload inside one naturally aligned 4- or 8-byte word. Preserve neighboring bytes and publish with one lock-free store. If necessary, grow to the end of that word. A platform without a suitable lock-free store returns an unsupported error. |

- With both exclusive locks held, validate the offsets, lengths, expected final size, and path identity before mutation. Complete zero-length edits without changing the file. Detach and unmap the cached read view before a size-changing edit, so the next read builds a view of the resulting length even after a partial failure. An overwrite within the existing length can retain the cached shared view.
- Use positioned I/O for regular writes and bounded chunks to move overlapping ranges. An atomic write uses a temporary shared writable view and the mapping fault guard. Check protection availability before resizing for an atomic write. Any view used by the writer is released during that operation.
- Flush at session end and before an atomic write reports success. Use `fsync()` on POSIX and `FlushFileBuffers()` on Windows. On Windows, flush the atomic write's mapped view with `FlushViewOfFile()` before flushing the file handle. At finalization, check the expected final length and path identity before returning success.
- Use `MAPPED_ERR_WRITE_INCOMPLETE` if resize, byte movement, or publication failed after the file may have changed. Use `MAPPED_ERR_FLUSH_FAILED` if the edit reached writeback but the flush failed. Use `MAPPED_ERR_WRITE_UNCONFIRMED` if final checks or cleanup failed after mutation. All three tell the caller to inspect the file before retrying.

### Thread-local write session

`mapped_write_begin()` opens the file and holds both exclusive locks until `mapped_write_end()`. Each thread can have one active session. Write, insert, and erase use that session and perform edits immediately. Each offset refers to the result of the preceding edits. Edit calls and end return `MAPPED_ERR_NO_WRITE_SESSION` if the calling thread has no active session. End the session before starting another path-based operation on that thread.

After the first edit error, subsequent edits return that error. Pair every successful begin with an end on the same thread. End flushes once if bytes or size may have changed, preserves the first error, and releases both locks even when flushing fails. Previously applied edits may remain in the file. Atomic overwrite stays a separate path-based operation.

On Windows, a session can reuse one writable view for overwrites that preserve the file length. End flushes and unmaps that view before flushing the file handle. An edit that changes the file length flushes and unmaps any active writable view before resizing. Positioned I/O serves size-changing edits and overwrites when a writable view is unavailable. Path identity checks use a metadata-only handle on Windows.

## Fault handling and replacement after readers drain

On POSIX, the library owns one process-wide SIGBUS handler and a fixed checkpoint registry. Recover from a kernel-reported `BUS_ADRERR` inside the faulting thread's registered view, or from the qualifying Darwin fault described below. Unrelated SIGBUS signals follow the default fatal behavior, and SIGSEGV retains its ordinary process behavior. On Windows, use a scoped SEH filter for `EXCEPTION_IN_PAGE_ERROR` whose fault address is inside the current view.

The operation clears the POSIX checkpoint or leaves the Windows SEH boundary, then handles the fault in ordinary execution. An atomic-write fault returns `MAPPED_ERR_WRITE_INCOMPLETE` if the operation may have changed the file, or `MAPPED_ERR_MAPPING_FAULT` otherwise. A read fault updates the cache as follows.

1. Mark the faulted view retired under the pool mutex. The faulting call releases its pin and returns `MAPPED_ERR_MAPPING_FAULT`. A later fault from another callback on that view returns the same status.
2. Let callbacks that already pinned the view finish on their own threads. At read completion, check retirement and release the pin under the same mutex that protects retirement. If the view retired before completion, return `MAPPED_ERR_VIEW_INVALIDATED` in place of the callback status. Calls whose completion was already committed keep their result. Callers discard outputs from failed reads and may retry the whole call.
3. Readers that have yet to pin a view sleep while retirement is in progress, without holding read admission, the native lock, or a checkpoint. A reader that discovers retirement after acquiring access releases that access before waiting. The last user unmaps the retired view, releases its slot after unmapping, and notifies waiters. A pending writer keeps priority under the normal file admission rules.
4. The next admitted reader samples the file size and builds the replacement. Other readers wait for that mapping attempt and then share a successful replacement. If mapping fails, the caller making that attempt returns a mapping error and a later read may try again. Each invocation calls its callback at most once.

## Fault guard ownership and lifetime

- On first use, each linked copy finds the dispatcher through a named Unix-domain socket on POSIX or a named pipe on Windows. The copy that claims the endpoint retains its loaded image for the life of the process. The listener shares the API address with verified peers in the same process and serves discovery only. Each copy caches the address and calls directly into the shared pool, session state, and guard on the caller's thread. Initialize outside loader callbacks and use the library after `exec` when starting a child of a multithreaded process.
- The dispatcher serializes lazy SIGBUS installation. Accept the default SIGBUS disposition and, on Android, the built-in debuggerd handler from the system dynamic linker. When chaining debuggerd, preserve its signal mask and flags and let it handle unrelated faults. Leave application-installed handlers in place and return a protection error before invoking the callback. The host must leave the installed handler in place. [Android debuggerd signal registration](https://android.googlesource.com/platform/system/core/+/62a9f32/debuggerd/handler/debuggerd_handler.cpp)
- Keep checkpoint registration private to this instance. Reserve one slot per active callback and publish the thread and view with signal-safe, lock-free operations only after `sigsetjmp()` establishes the checkpoint. Clear the registration on normal return and recovery. Return a protection error if SIGBUS is blocked or the registry is full.
- On all targets, reject recursive calls before waiting for file access and keep resource ownership outside the callback's protected frame.
- Callbacks must follow POSIX nonlocal-jump restrictions. They must leave SIGBUS settings alone, keep resources requiring cleanup outside skipped frames, and access the view only from the calling thread. Thread cancellation during an invocation is outside the initial contract.

## macOS backend

The native suite passed before the shared dispatcher was added. The current
dispatcher and plugin tests compile for Apple Silicon and Intel. Repeat the
native suite with the dispatcher and record the tested architecture, SDK, and
runtime.

- Use the shared POSIX backend for device and inode identity, blocking file admission, mappings, positioned I/O, and `fsync()`. Build with Apple Clang using the public Darwin SDK, exposing Darwin declarations in the implementation with `_DARWIN_C_SOURCE`. Use public `F_OFD_SETLK` and `F_OFD_SETLKW` constants. If the SDK omits them or the running system rejects a valid OFD lock request as unsupported, return an unsupported-operation error before entering a callback or making an edit. [Apple Darwin lock declarations](https://raw.githubusercontent.com/apple-oss-distributions/xnu/main/bsd/sys/fcntl.h)
- Use the same lazy `sigaction()` installation and per-thread recovery checkpoints as the other POSIX targets, with one dispatcher per process. A preexisting SIGBUS disposition gets the standalone library's protection error.
- Darwin can report a mapped page fault as `BUS_ADRALN`. Read the saved machine exception through `ucontext_t` from `<sys/ucontext.h>`. On Apple Silicon, require exception class `0x24` (user data abort) and a translation-fault status from `0x04` through `0x07`. On Intel, require page-fault trap 14. On both, also require the fault address to be inside the current thread's registered view. Send all other cases through the ordinary unrelated-signal path.
- Build and run the standalone tests natively on Apple Silicon and Intel. Use `vm_kernel_page_size` from `<mach/vm_page_size.h>` to size the truncate-and-access fault fixture. Verify the Darwin classifier, cooperative OFD locking with a second process, and the shared drain-and-remap behavior after a real fault. Establish the oldest supported SDK and macOS runtime from native verification.

## Implementation and verification

Build the standalone CMake target from `mapped_file_io.c` and `mapped_file_io.h` in C11 or later. The default build produces a static library. Set `BUILD_SHARED_LIBS=ON` to build a shared library. Link a small C consumer directly to this target on each platform.

1. Verify that read callbacks execute once on the caller's thread. Cover empty files, aliases, and reading a file without write access when running as an unprivileged user.
2. Verify concurrent same-file readers, writer exclusion across aliases, and independent calls for different files. With readers active, start a writer and then more readers. Verify that the writer waits for the active readers, the new readers wait while the writer is pending or active, and a group of readers can enter once the writer releases access. Verify shared and exclusive native locks against another process on each platform. Cover pool exhaustion and idle eviction.
3. On POSIX, trigger a real mapped-file SIGBUS by truncating a file from another process. Hold a second reader in its callback across retirement and verify that a new reader waits. Let the held callback return normally and verify that its call reports view invalidation. Verify that the waiting reader builds the replacement only after the old view is unmapped and sees the new length. Also cover a second callback that faults, a writer waiting during retirement, and replacement with a full pool once the old slot becomes free.
4. On POSIX, verify that shrinkage without a fault leaves the current view in place. On Windows, verify filtered in-page fault recovery and idle view release. Verify recovery after mapping failure or capacity exhaustion. Cover recursive entry on all targets. On POSIX, use subprocesses to test concurrent first use, an already claimed SIGBUS disposition, blocked SIGBUS, checkpoint exhaustion, and unrelated signals.
5. Verify large overwrites, extension with a gap, insertion and deletion across move chunks, and a new read after each size change. Verify atomic-store alignment, neighboring bytes, and growth near EOF. Inject edit, flush, and finalization failures to verify the status in each case, including when cleanup also fails.
6. Race first calls from two separate plugins in both embedded and mixed static/shared configurations. Verify a shared mapping, recovery after a mapping fault, a write session spanning calls from both plugins, and successful calls after unloading and reloading the plugin handles.
