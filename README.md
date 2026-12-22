# Mapped file I/O

A 64-bit C library for batched reads, overwrites, inserts and erases on
POSIX and Windows. Readers can use a file without a backup. Writers stage
an updated image on disk before changing the source. See
[Backups and recovery](#backups-and-recovery) for failure handling.

## Use with CMake

Use CMake 3.21 or later with a C23 compiler. With this checkout in
`mapped-file-io`, add the following after defining your executable.

```cmake
add_subdirectory(mapped-file-io)
target_link_libraries(my_app PRIVATE mapped_file_io)
mapped_file_io_enable_inlining(my_app)
```

The last line enables link-time optimization for Release and RelWithDebInfo
when supported. Omit it to keep ordinary separate compilation. With Clang
outside CMake, use `-O3 -flto` when compiling and linking both files.
On Windows the CMake target propagates the asynchronous exception flags for
Clang. MSVC 19.44 uses its latest C mode with a compatibility definition for
`nullptr`. Native C23 compilers use the language keyword.

## Mapped-file batches

Build [mapped_file_io.c](mapped_file_io.c) for a 64-bit target
and include [mapped_file_io.h](mapped_file_io.h). Execute
scopes outside loader callbacks. Keep each object in the copy that opened it.

On POSIX, call `mapped_file_executor_set_single_instance()` when the
process contains one copy. For multiple embedded copies, call
`mapped_file_executor_set_lock_path(path)` on each with the same absolute
path to a stable, empty lock file in a private directory. The library
creates the file if needed. Reserve its name and inode until cooperating
copies shut down. Windows uses native SEH and runs without configuration.

For reads, `thread_count` is a positive maximum including the caller.
The executor uses the smaller of that number and the job count. One
participant runs all callbacks in submission order. With multiple
participants, each gets one initial callback and then claims groups of
up to 64 callbacks using an atomic counter. Smaller batches use smaller
groups. The caller chooses the participant limit on every platform.
Additional workers are created on demand and retained
until shutdown. Choose a practical limit for your system. If the pool
cannot grow, the batch fails before callbacks run. The caller plans edits
and coordinates publication.
For sparse changes covering at least 256 pages or transfers of at least
16 MiB, it can share disjoint copies with three pool workers. If worker
startup fails and the pool rolls back cleanly, the caller performs the
copies. If rollback fails, the write returns `MAPPED_FILE_INVALID_STATE`
before staging and the executor rejects further operations. Atomic
overwrites and first-stage rebuilds run on the caller. Quiesce
callers and call `mapped_file_executor_shutdown()` before unloading a plugin
with workers. Shutdown joins the workers and resets configuration.

Each copy admits one operation at a time. POSIX copies also serialize
nonempty scopes across unrelated files while using the process-wide
`SIGBUS` handler. It restores the previous handler before releasing the lock. The library pins the handler image for process lifetime.
An incompatible existing handler prevents execution. A failed restoration
requires restarting the host. After fork, exec before using the library.
Windows uses structured exception handling and `LockFileEx`. POSIX uses
`flock` for signal coordination and open-file-description locks for the data. The POSIX filesystem must support OFD locks, and other
writers must cooperate for those locks to serialize file access.

### Reading and editing

The example submits a one-participant read with one retry.

```c
#include "mapped_file_io.h"

static mapped_file_status length(const uint8_t *data, size_t size, size_t *out)
{
    (void)data;
    *out = size;
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(length, (size_t *, out));

/* The caller has configured the POSIX executor. */
mapped_file_status read_length(const char *path, size_t *out)
{
    mapped_file *file = nullptr;
    mapped_read_batch batch = {0};
    size_t result = 0;
    mapped_file_status status = mapped_file_open(&file, path, nullptr);
    if (!status) status = MAPPED_READ_BATCH_ADD_CALLBACK(&batch, length, &result);
    if (!status) status = mapped_file_execute_read_batch(file, &batch, 1, 1);
    mapped_read_batch_free(&batch);
    mapped_file_status close_status = mapped_file_close(file, false);
    if (!status) status = close_status;
    if (!status) *out = result;
    return status;
}
```

A batch copies argument records and edit payloads and owns its storage.
Keep pointer targets alive through execution and pass the batch by address.
The size functions report successfully queued records. The first failed add or reserve
latches its status, including `MAPPED_FILE_OUT_OF_MEMORY`. Execution runs no
jobs on a latched error. Every execution clears queued work and errors,
including on failure.

Use `{0}` to release storage automatically at execution. Use
`{.reuse = true}` to keep capacity for the next batch. Rebuild callers
with the updated header because both public batch structures gained a field.

| Action | `{0}` | `{.reuse = true}` |
| --- | --- | --- |
| Execute | Releases storage | Keeps capacity after all workers and retries finish |
| Clear | Discards pending work and errors, keeps capacity | Same |
| Free | Releases storage and resets the batch | Same, including resetting `reuse` to false |

Free reusable batches once at the end of their lifetime, including on error
paths. Also free a one-shot batch if you stop before execution. Closing a file
or shutting down the executor does not free caller-owned batches.

This example reads the current length using the callback above, then appends
a block at that offset. Both batches grow automatically. No clear is needed
between rounds.

```c
mapped_file_status append_blocks(mapped_file *file, const uint8_t *blocks,
                                 size_t count, size_t width)
{
    mapped_read_batch reads = {.reuse = true};
    mapped_edit_batch edits = {.reuse = true};
    mapped_file_status status = MAPPED_FILE_OK;
    for (size_t i = 0; i < count && !status; ++i) {
        size_t size = 0;
        status = MAPPED_READ_BATCH_ADD_CALLBACK(&reads, length, &size);
        if (!status) status = mapped_file_execute_read_batch(file, &reads, 1, 1);
        if (!status) status = mapped_edit_batch_add_insert(&edits, size, blocks + i * width, width);
        if (!status) status = mapped_file_execute_edit_batch(file, &edits);
    }
    mapped_read_batch_free(&reads);
    mapped_edit_batch_free(&edits);
    return status;
}
```

Every read callback returns `mapped_file_status`. Its first two parameters
are `const uint8_t *` and `size_t`, in that order. Choose any parameter names.
The executor supplies the same read-only view and byte count to every job
in that scope. An empty file supplies `nullptr` and zero. List up to 16 extra typed
arguments in `MAPPED_READ_DEFINE_CALLBACK`. The two supplied parameters are separate.
The executor reserves guard, backup and write failures. Returning any of
these from a callback produces `MAPPED_FILE_INVALID_ARGUMENT`.

If you know the workload, call
`mapped_read_batch_reserve(&batch, additional_jobs, total_argument_bytes)`.
Count only the argument records for the new callbacks. The library packs
them back to back. A callback with no extra arguments contributes zero
bytes. For a typed callback such as `length`, use the size of the generated
record, `sizeof(mapped_read_args_length)`. For raw callbacks, sum the
`arg_bytes` values. Do not include the file bytes you plan to read.

```c
mapped_read_batch batch = {.reuse = true};
mapped_file_status status = mapped_read_batch_reserve(
    &batch, 64, 64 * sizeof(mapped_read_args_length));
```

Reservation is optional. It preserves queued jobs and submits no new work.
The library adds space for its header and job metadata, then rounds the
allocation once. If the jobs or arguments need more space, the batch grows
automatically.

#### Raw callback arguments

`mapped_read_batch_add_raw` copies the supplied bytes. Pointers within the
record still refer to caller-owned objects that must live through execution.
Pass `nullptr, 0` for a callback with no arguments.

**Raw callbacks can receive unaligned bytes.** If you previously cast the
argument pointer to a struct or scalar pointer, use `memcpy` into a local
object before accessing its fields. The generated typed adapters already
do this. A callback reading individual bytes can access them directly.

```c
typedef struct { size_t *out; } length_args;

static mapped_file_status raw_length(const uint8_t *data, size_t size,
                                     const void *args)
{
    (void)data;
    length_args local;
    memcpy(&local, args, sizeof local);
    *local.out = size;
    return MAPPED_FILE_OK;
}

mapped_file_status queue_length(mapped_read_batch *batch, size_t *out)
{
    length_args args = {.out = out};
    return mapped_read_batch_add_raw(batch, raw_length, &args, sizeof args);
}
```

#### Read execution

Keep the same `mapped_file` object across reads to reuse its mapping.
Before callbacks, the library accepts current size and modification time
for the same file and remaps when they change. It checks the open handle
and the named path both before and after the read. Windows keeps an idle view
when the filesystem can notify the library before a conflicting open.

With one participant jobs run in submission order. With several participants
callbacks can run concurrently. A fault can abandon a callback immediately.
Keep cleanup outside callbacks, keep mapped pointers within their callback,
and avoid holding locks across mapped accesses, waiting on another job or
entering another mapped scope. Reset tentative outputs at the beginning of
each invocation and discard them if the read fails. Callback side effects
must be safe to repeat if retries are enabled.

`mapped_file_execute_read_batch(file, &batch, max_retries, thread_count)` can replay the whole batch after
a genuine mapped fault or a detected same-file metadata change. The library
stops assigning jobs when it detects the fault, waits for active jobs to
leave, retires the old mapping and revalidates the file before retrying.
Zero means one attempt. A callback status, replacement, guard failure,
or cleanup failure ends the call. Reads never access the backup path.

For an edit, initialize `mapped_edit_batch batch = {0}` and append with
`mapped_edit_batch_add_insert`, `mapped_edit_batch_add_erase` or
`mapped_edit_batch_add_overwrite`. Submit with
`mapped_file_execute_edit_batch(file, &batch)`. All offsets refer to the
original bytes. Inserts at the same offset keep submission order. Erases
affect original bytes only. Later overwrites win on surviving bytes.

If you know the workload, call
`mapped_edit_batch_reserve(&batch, additional_edits, additional_payload_bytes)`
before adding jobs. Include the bytes of overwrites and inserts. Erases
only need an edit record. The reservation is optional and does not submit
edits. Further adds still grow the batch automatically. A failed reservation
latches its error until execution, clear or free.

```c
mapped_edit_batch batch = {0};
mapped_file_status status = mapped_edit_batch_reserve(&batch, 3, 64);
if (!status) status = mapped_edit_batch_add_overwrite(&batch, 128, first, 32);
if (!status) status = mapped_edit_batch_add_insert(&batch, 512, second, 32);
if (!status) status = mapped_edit_batch_add_erase(&batch, 800, 16);
if (!status) status = mapped_file_execute_edit_batch(file, &batch);
mapped_edit_batch_free(&batch);
```

The planner checks bounds and edit order together. Sorted, disjoint
overwrites need just one output piece per edit. Mixed batches that can
be processed in order also reserve room for shifted original bytes.
For unordered edits, the planner sorts submission indices once. It uses
stable insertion sort below 64 edits and stable radix sort from 64 onward.
If edits overlap, the planner reuses that order and tracks the newest
active overwrite by its submission index.
Each file can retain up to 1 MiB of planning scratch until close. Larger
temporary allocations are released at the end of the edit.

Both edit entry points lock and validate the source and stage the new image
in the backup. When the backup already represents the accepted source,
the library writes only the changed ranges. It copies adjacent changes into
the source together. It issues one encompassing dirty-page flush per
mapping when bytes changed, then syncs that file's descriptor. Backup
confirmation precedes all source changes. Growth precedes publication and
shrinkage follows it. Truncate-only edits can sync without a dirty-page
flush. Writes have no changed-area heap buffer and never replay.

`mapped_file_execute_atomic_overwrite(file, offset, data, size)` stages
the containing word with one native atomic store in the backup. It confirms
the backup, then publishes the same word with one native atomic store.
The patch must fit a supported, naturally aligned 4- or 8-byte word wholly
inside the file. The store preserves neighboring bytes. Evaluate `errno`
or `GetLastError()` immediately after a native failure.

### Backups and recovery

Pass `nullptr` as the backup path to open a read-only handle. Nonempty
edit batches and nonzero atomic overwrites return `MAPPED_FILE_INVALID_STATE`
on this handle. Refresh keeps it read-only. Closing it with `delete_backup`
set to true leaves existing files alone.

For writes, pass a nonempty backup path to `mapped_file_open`. A relative backup
path resolves beside the source. Open takes the source descriptor and
metadata. Reads map the source on demand. Open, reads, empty batches
and zero-byte atomic overwrites leave the backup path untouched.

The first valid nonempty write creates a fresh backup at that path. Move
a previous backup first if you need to keep it after the write. When a
regular file with one link already exists there, the executor builds and
flushes a new image in the same directory before replacing it. The previous
image survives a failed build or rename. This replacement needs space for
both images. A process killed before replacement can leave a temporary
`.mfio-*.tmp` file. The source is only modified after backup confirmation.
Further writes to the same source reuse the stage in place.
Source and executor guard aliases, symlinks,
directories and other nonregular paths are rejected. Reserve the backup
name and its parent directory for the session. POSIX file locks protect
against cooperating writers and do not prevent unrelated processes from
renaming files in that directory.

`mapped_file_close(file, false)` keeps the backup. The backup is the
post-edit image. `mapped_file_close(file, true)` deletes a healthy owned
backup after verifying the backup name and checking the source identity,
size and modification time against the last confirmed write. A detected
source change or an explicit refresh prevents deletion until another write
is confirmed. This also protects a refreshed source whose size and timestamp
match the old version. A refused deletion preserves the backup and returns
`MAPPED_FILE_BACKUP_CLEANUP_FAILED`.

A failed write that started staging leaves its backup in place even on
delete-close. If staging fails and cleanup also fails, the write reports
the original error. Close reports `MAPPED_FILE_BACKUP_CLEANUP_FAILED` for
the cleanup error with either value of `delete_backup`. Check for a
remaining `.mfio-*.tmp` sibling. Close consumes the object even on error.

A write rejected with `MAPPED_FILE_CHANGED` leaves the object usable for
reading. Refresh explicitly and recompute offsets before writing. A
successful read can accept new source metadata for reading only.
An explicit refresh accepts the current source for writing. It rejects a
source name that resolves to the owned backup while the backup has its
own name. If a healthy backup was moved to the source name, refresh releases
its old staging handle so the next write can create a separate backup.
After a successful refresh, the next nonempty write rebuilds
the healthy backup even when the identity, size and timestamp match. This
covers an external overwrite within a single timestamp. Explicitly refresh
after an external edit. Metadata checks alone cannot detect every mutation.

`MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED` means the source write was
confirmed and cleanup of a view, data lock or signal guard failed. Inspect
the files and preserve the staged image. If SIGBUS handler restoration
fails, this executor rejects further scopes and cooperating copies can
block on its lock until the host restarts.

After a staging or publication failure, close the object and inspect both
files. `MAPPED_FILE_PARTIAL_WRITE` reports completed source work with
more remaining. `MAPPED_FILE_WRITE_UNCONFIRMED` reports an uncertain
source mutation or confirmation. Once the backup was confirmed, it holds
the forward image intended for the source. An interruption before
confirmation can leave an incomplete backup. Keep or move the backup
until you have verified it and selected the version to recover. Reopen
after recovery. Process interruption tests cover the observed bytes and
system-call ordering. The library provides no power-loss guarantee or
persistent commit marker.

### Testing

```sh
cmake -S . -B build-mfio -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang
cmake --build build-mfio --parallel
ctest --test-dir build-mfio --output-on-failure
```

Standalone test builds treat warnings as errors by default. Use separate
build directories with `-DMAPPED_FILE_IO_SANITIZER=address,undefined` or
`-DMAPPED_FILE_IO_SANITIZER=thread`. Run ThreadSanitizer on macOS and Linux.
The Nomad runner defaults to strict and ASan + UBSan builds. For a line and
branch report, run `sh tests/coverage.sh build-mfio-coverage`
with matching Clang and LLVM tools in a fresh directory.

GitHub Actions covers Intel Macs, Linux, Windows and the Android build.
Run the three macOS ARM64 profiles manually on Apple silicon from the
repository root. Each profile builds in its own directory.

```sh
(
    set -e
    for sanitizer in none address,undefined thread; do
        config=Release
        if [ "$sanitizer" = address,undefined ]; then config=Debug; fi
        build="build-arm64-$sanitizer"
        cmake -S . -B "$build" -DCMAKE_C_COMPILER=/usr/bin/clang \
            -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_BUILD_TYPE="$config" \
            -DMAPPED_FILE_IO_SANITIZER="$sanitizer"
        cmake --build "$build" --parallel
        ctest --test-dir "$build" --output-on-failure --no-tests=error
    done
)
```

See [platform validation and test options](tests/FINAL_VALIDATION.md)
for the compiler matrix, coverage, Android instructions and limitations.

The [portable benchmark](benchmarks/README.md) compares standard buffered
I/O and mapped batches with automatic growth, reservation and reuse. It
reports explicit synchronization separately and checks each result.
