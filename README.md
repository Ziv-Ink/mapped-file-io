# Mapped file I/O

Use this C++23 utility to parse or edit regular files of any format. A read callback
receives the file as a `std::span<const std::byte>`. The caller defines what the
bytes mean and supplies the file at each `run()`. See the [caller examples](CALLER_GUIDE.md).

## Build and link

Copy this directory into a project and link the CMake target from each consumer.

```cmake
add_subdirectory(mapped_file_io)
target_link_libraries(my_program PRIVATE mapped_file_io::mapped_file_io)
```

Include `<mapped_file_io.hpp>` and use the `mapped_file_io` namespace. The examples below assume `using namespace mapped_file_io;` in the caller's source file. CMake compiles a static archive containing common code and the backend for the **target**. Consumers can include the header after system headers, define callbacks in separate translation units and pass a batch between them. Callback templates compile in the caller. Keep C++ exceptions enabled.

| | 64-bit POSIX | 64-bit Windows |
| --- | --- | --- |
| Toolchain | C++23, 64-bit file offsets | Native MSVC with /EHsc |
| File arguments | Path or borrowed `int` descriptor | UTF-8 path |
| Backup arguments | New pathname or writable descriptor | New pathname on NTFS |
| Mapped reads | Pooled descriptors and idle views, per-thread SIGBUS checkpoint | Pooled handles and views shared by active readers, per-thread SEH |

The target carries thread and loader requirements, the Linux/Android dispatcher export, or the Windows SDK libraries as applicable. On Linux/Android, a final executable or plugin must leave `mapped_file_io_dispatcher_v1` visible in its dynamic symbol table when multiple images use the library. Blanket linker settings that hide all static-archive symbols can hide this symbol. On macOS link one copy per process.

To build and run the standalone tests from this directory:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DMAPPED_FILE_IO_BUILD_TESTS=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure --no-tests=error
```

The [test guide](tests/README.md) includes the Android runner and filesystem requirements. Tests default on for the standalone project and off when added by a parent. With embedded tests enabled, call `include(CTest)` or `enable_testing()` at the parent build root for discovery. `BUILD_TESTING=OFF` suppresses the test targets. `MAPPED_FILE_IO_BUILD_BENCHMARKS=ON` builds the optional [benchmark tools](benchmarks/README.md). `MAPPED_FILE_IO_DISABLE_ATOMICS=ON` builds the library with atomic overwrite disabled. All three are CMake options.

## Batch interface

Build caller-owned batches, then pass the batch and a pathname or descriptor to
one synchronous execution function. The `ReadBatch` or `WriteBatch` argument selects
the `run()` overload. There is no bind step or internal pending queue.
The batch and submission APIs are `noexcept`. Appending performs no file access and
returns `void`. Batch construction, reservation and write-batch copying catch exceptions
and store the first error, available through `batch.error()`. Further appends and
reservations do nothing while an error is stored. `run()` returns that
error before accessing the file, invoking callbacks, creating a backup or applying edits.
`clear()` discards requests and resets the error. Submission itself does not reset it.
Internal exception handling remains enabled; this is not a `-fno-exceptions` build.

| Operation | Call |
| --- | --- |
| Append a read callback | `reads.add(callback, arguments...)` |
| Execute reads | `run(path_or_fd, reads)` |
| Execute compute-heavy read jobs | `run(path_or_fd, reads, ReadHint::compute_heavy)` |
| Append an overwrite | `writes.overwrite(offset, bytes)` |
| Append an insertion | `writes.insert(offset, bytes)` |
| Append an erasure | `writes.erase(offset, length)` |
| Execute edits | `run(path_or_fd, writes, backup_path_or_fd, failure)` |
| Immediate atomic overwrite | `atomic_overwrite(path_or_fd, bytes, offset)` |

`ReadBatch` and `WriteBatch` each support `reserve(count)`, `clear()` and a read-only
`requests()` view. Submission leaves the batch intact on success or failure; repeat it
only deliberately. In particular, retrying an insertion after `partial_write` can apply
it twice. Destroying a batch discards requests without executing them. Read batches retain
job storage across clear/refill; clear still destroys each callable and releases its
captures immediately. Moving a batch transfers that storage without moving its jobs.
A batch selects
its file at submission, so the same batch can be submitted to another file.

The backup and `WriteFailure*` default to no backup and no diagnostic output.
For a diagnostic without a backup, use `run(path_or_fd, writes, {}, &failure)`;
`{}` still means no backup. On POSIX, an `int` selects the backup-descriptor overload.
`run(path_or_fd, writes, backup_fd, &failure)`. Atomic overwrite remains separate.

A POSIX backup descriptor must be writable (`O_WRONLY` or `O_RDWR`), identify a regular
file, and refer to a different file identity from the original.
`O_APPEND` is rejected. Existing backup contents may be replaced, including shortening
the file. The descriptor is borrowed; its file position and ownership are preserved.
Its pooled file object and cooperative exclusive lock are held through original-file
finalization. A busy backup returns an error instead of waiting while holding the
original lock. Keep both descriptors open and their flags stable during submission.

The complete pre-edit copy is written, flushed, and checked for identity and length;
original mutation starts only after those descriptor checks and the backup file flush succeed.
If backup copying fails, the original stays unedited and the backup may be incomplete.
If the original fails after backup success, the pre-edit backup remains intact.
The pooled original retains its backup copy buffer for reuse; its writer lock protects
that buffer, and different pooled originals own separate buffers.
Descriptor backups do not resolve or verify a pathname, check a sibling recovery marker,
or flush a directory. `BackupState::durable` for a backup fd means its complete file
contents were flushed; it does not promise durable directory publication or discovery
after restart. The caller owns the backup's name/URI and publication lifecycle.

```cpp
std::byte first{};
ReadBatch reads;
reads.add([](MappedFileBytes bytes, std::byte &result) noexcept -> std::error_code {
    if (bytes.empty()) return FileError::unexpected_eof;
    result = bytes.front();
    return {};
}, first);
auto error = run(path, reads); // POSIX also accepts run(fd, reads).
// Use first only after overall success.

WriteBatch writes;
writes.overwrite(0, std::span<const std::byte>(&first, 1));
if (!error) error = run(path, writes, "before-edit.backup");
```

Read callbacks take `MappedFileBytes` (`std::span<const std::byte>`) first and
return `std::error_code`, with `noexcept`. By-value parameters must have trivial copy
construction and destruction, because invocation copies them inside the mapped-access checkpoint. Scalars, pointers and spans are supported; pass owning objects such as
`std::shared_ptr` by reference or pointer instead. Reference arguments and spans
borrow caller storage. Keep outputs and edit payloads alive
and stable through submission. Independent callbacks can run on workers; put dependent
operations inside a single callback. Do not modify, move or destroy a batch during
submission, or submit the same read batch concurrently with shared mutable arguments.

POSIX path calls use pooled descriptors. Descriptor calls borrow the supplied descriptor
without closing it or changing its file position. Keep it open, with stable flags, and
do not independently manage OFD locks on it or its duplicates during the call.
Descriptors are revalidated each submission, so reusing an integer descriptor cannot
select a stale pooled file. Mappings and synchronization are pooled by device/inode.
Borrowed submissions for the same inode serialize across participating library copies
to protect shared-OFD lock lifetimes;
independent read callbacks within a batch still use the worker pool.
Descriptor calls follow the open file, including after rename or unlink when the
filesystem still permits the required descriptor operations.
A shared-storage FUSE provider can fail final identity/size verification after
unlink; the library reports that failure instead of bypassing those checks.
Mapped descriptor writes require `O_RDWR`,
reject `O_APPEND`, and use descriptor identity and size checks before and after mutation.
They do not require a pathname or inspect a sibling recovery marker. Path calls retain
those pathname checks. Keep one filesystem/provider representation for a file when
mixing calls: path and provider aliases exposing different device/inode identities
are not automatically merged into one pool entry or proven to share kernel locks.

## Safety and lifetime

- The POSIX pool retains descriptors and read mappings, verifies file identity, and
  uses shared/exclusive OFD locks. Each library image owns its pool and workers.
- Mapped access stays inside a checkpoint on the accessing thread. Callbacks must
  be replay-safe and use signal-safe operations, with the read-output allocation
  exception below. Keep resource owners outside any frames that a fault could skip.
  Mapped pointers and spans are valid only for the current attempt.
- On POSIX and Windows, a read callback may read a count, allocate the output
  array, and fill it in a single `run`. Copy and validate the count first. Use
  only ordinary memory while allocating the array, installing it in an owner
  that outlives `run`, and releasing any previous array. Complete those steps
  before accessing mapped bytes again. Return an error code if allocation fails.
- A retry starts at the beginning of the callback. Writes to caller-owned output
  from the previous attempt survive. Reread the count from the current view,
  reuse or replace the storage to fit, and overwrite every entry from index zero.
  A zero count yields an empty result. Publish the output only after `run` succeeds.
- Recognized in-range mapping faults trigger bounded read recovery with a refreshed
  view. An ordinary write is not replayed after publication starts. A write that
  may have changed the original returns `partial_write`; `WriteFailure` retains
  the cause, affected ranges, backup state, and cleanup/flush information.
- Ordinary edits retain original-file coordinates and existing overlap rules.
  They gather source bytes before mutation, publish through a writable mapping,
  flush, and verify identity and final length. The whole batch is not atomic.
- A requested pathname backup is a complete, flushed, durably published and
  verified pre-edit snapshot before original mutation. Existing backup paths are
  not overwritten. Relative paths resolve beside the original pathname. With an fd
  original, a relative backup path needs an OS descriptor-path hint; if unavailable,
  the call fails before mutation. An absolute backup path needs no original-path hint.
  Backup-path publication checks remain in force; original recovery-marker checks
  apply only when the original was supplied by path.
- Atomic overwrite remains separate and immediate, with pathname overloads on both platforms and a borrowed-fd overload on POSIX.
  Descriptor atomic writes use the same `O_RDWR`, no-`O_APPEND`, descriptor-identity
  and size checks as ordinary fd writes. Its payload must fit in one
  aligned 4- or 8-byte word. The implementation preserves neighboring bytes and
  publishes with a lock-free `std::atomic_ref` store. Near EOF it can grow the
  file to the end of the enclosing word. It requires compatible alignment and checks identity, length and flush errors. Memory atomicity is not a
  power-loss transaction, and a later error does not undo a completed store.
- Linux/Android copies share the process-lifetime SIGBUS dispatcher and borrowed-fd
  admission registry, and pin participating library images. The admission remains held
  through kernel unlock; a busy backup admission fails without waiting. Incompatible
  older dispatcher layouts are rejected on joining rather than creating a second
  registry. All participating copies must use a compatible coordination ABI; old
  binaries cannot be made safe by loading a new copy alongside them. If another component replaces the handler,
  a later admission rejects the operation; it does not reinstall over that handler.
  macOS uses one linked copy. Unrelated signals remain fatal.
- Atomic capability is enabled on x86-64/AArch64 Linux, Android, macOS and native MSVC Windows when
  4- and 8-byte operations are lock-free with compatible alignment. Unsupported
  targets or `MAPPED_FILE_IO_DISABLE_ATOMICS` return `operation_not_supported`.
  CMake requires a 64-bit target.
- Locks are cooperative. An external writer ignoring them can still change the
  file; identity/size checks and mapped-read recovery do not provide snapshot isolation.


## Errors and write diagnostics

The error channel is `std::error_code`. An empty code means success. Errors can be
custom `FileError` values, standard `std::errc` values, or operating-system errors.
Internal exception conversion maps allocation failure to `not_enough_memory`,
length errors to `value_too_large`, system exceptions to their error code, and other
caught exceptions to `io_error`. A callback declared `noexcept` must not throw;
throwing through it terminates rather than reaching an outer conversion helper.

| Custom code | Meaning |
| --- | --- |
| `not_regular_file` | The source is not a regular file. |
| `unexpected_eof` | Required bytes were unavailable. |
| `atomic_conflict` | Retained error value for conflicting atomic edits; atomic submission is now separate. |
| `file_changed` | Identity or size checks detected a change. |
| `partial_write` | The original may have been changed; automatic retry is unsafe. |
| `recovery_required` | A pathname call found a legacy recovery marker. |
| `mapping_recovery_timed_out` | Bounded mapped-read recovery could not complete. |

The custom error category is named `mapped_file_io`.
Pathname writes check for a sibling recovery marker derived from the original
file's canonical path. For example, `records.backup.bin` is the reserved marker for
`records.bin`. Choose a different filename for an optional pre-edit backup.

For ordinary writes, pass `WriteFailure*` to retain the underlying `cause`, any
`cleanup_error`, the `stage` and `target`, optional request index and offsets,
starting/attempted sizes, failed and affected ranges, and original-change/flush/
truncate flags. `affected` has four slots and `approximate` indicates reduced range
precision. These fields are diagnostics, not a rollback log.

Backup states are `not_requested`, `not_published`, `published_unconfirmed`,
`durable`, and `path_changed`. Interpret them with the target and underlying cause;
fd durability and pathname publication have the different scopes described above.
Atomic overwrite exposes only the returned error code.

## Edit coordinates

All edit offsets refer to the original file. Overlapping overwrite bytes are won
by the later submitted overwrite. Erasures are merged; insertions at the same
original offset keep submission order. Inserts must be at or before original EOF,
and erased ranges must lie within the original. Overwrites can extend the file.
The planner resolves mixed edits before execution; jobs are not a sequence of
independent mutations against successively shifted file coordinates.

## POSIX implementation regions

| Region | Responsibility |
| --- | --- |
| Platform guards and headers | Enforce platform and offset width. |
| Tuning | Keep worker, recovery, planning and buffer settings together. |
| Mapped signal dispatcher | Process coordination and thread-local checkpoint ownership. |
| File pool | Identity, descriptor slots, leases, mappings and locks. |
| Shared file I/O | Exact positioned helper operations. |
| Worker execution | Reused workers and synchronous completion. |
| Mapped reads | Admission, callback dispatch, mapping refresh and bounded recovery. |
| Mapped writes | Validation, layout planning, backup, staging, publication and finalization. |
| Atomic overwrite | Separate checked lock-free mapped store. |
| Batch submission API | Path/fd `run()` overloads and early batch-error rejection. |

## Tuning and retained storage

The current source defaults to 16 pooled file entries and up to four workers.
Ordinary read batches become eligible for parallel execution at 16 jobs;
`ReadHint::compute_heavy` lowers that threshold to two. A hint does not guarantee
parallel execution. Staged mixed/overwrite work has separate 4 MiB thresholds and
a 4096-byte minimum piece size. Edit validation has its own worker threshold.
These are implementation settings, not API guarantees or universal optimums.

Recovery currently uses a 50 ms poll interval, a 200 ms stability window and a
one-second recovery budget. The POSIX dispatcher has 32 checkpoint slots. Consult the Tuning region
before changing or interpreting these defaults.

Read batches retain their job arena and pointer-index capacity after `clear()`;
captures are destroyed immediately. Write batches retain request-vector capacity.
Batch destruction releases their storage. `reserve()` reserves request/index
capacity; it does not promise allocation-free construction of arbitrary callbacks.
Different callable sizes and alignments can grow retained arena capacity.

Each pooled original lazily retains a 256 KiB backup buffer after using backups,
up to 4 MiB across 16 such entries per library image. Eviction/destruction releases
it. POSIX caches read mappings and owned descriptors until refresh, eviction or
pool destruction. Windows pools file handles and releases each view after its last active reader. Borrowed descriptors remain caller-owned. Operation staging is
released after execution; parked workers retain their runtime storage.

There is no fixed process-wide RAM cap. Mapping residency depends on the files and
pages touched, batch capacity depends on workload history, and the allocator may
retain freed pages.
