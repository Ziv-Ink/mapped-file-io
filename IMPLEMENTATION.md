# How mapped file I/O works

The [README](README.md) covers the public API. This page follows a batch
through [mapped_file_io.c](mapped_file_io.c). The tuning values below
describe the current implementation. Windows and POSIX use the same
planner, scheduler and thresholds.

## Where a batch stores its data

Each batch owns one allocation. Job records grow from the front and the
bytes they refer to grow from the back.

```text
low address                                                high address
| header | job 0 | job 1 |        free space        | args 1 | args 0 |
```

An edit batch stores inserted and overwritten bytes in place of the
callback arguments. An erase only takes up a job record.

With automatic growth, `grow_arena` starts at 1 KiB and doubles the
capacity until the request fits. After `realloc`, it moves the occupied
tail to the end of the larger allocation. Each job stores its distance
from the end, so none of the offsets need updating.

Reserve accounts for existing jobs, the additional jobs and the total
additional bytes. It rounds the allocation once and keeps any capacity
the batch already has. The job records are aligned. The arguments are
packed together, so a raw callback must copy them into an aligned local
object before accessing typed fields. The generated adapters do this
with `memcpy`.

Execution takes ownership of the queued work. The data stays alive
through all retries and until the last worker finishes. `release_batch`
then frees the allocation or gives the empty allocation back to a batch
with `reuse` enabled.

## Locking and mapping lifetime

Opening a file records its identity, size and modification time. The
library maps it on first use. Each nonempty operation compares the
descriptor with the path under the data lock and checks again before
reporting success.

On POSIX each handle keeps one snapshot of the last successful source
open. Opening or refreshing the handle establishes read access. The
first write needs an `O_RDWR` open, which covers reads and writes. Before
reusing that access, the library checks the effective user and group
and compares the path's device, inode, size, modification time, change
time, mode, owner and group with the snapshot. If a check fails or the
operation needs more access, it tries the requested open again. A new
read-only open replaces any previous write validation, even when the
retained descriptor is still writable.

A confirmed write updates the snapshot's timestamps and size if the
identity, mode, owner and group still match. A read never advances the
snapshot this way. A failed execution discards the validation. Changes
to supplementary groups or external access policy can go undetected
when the checked fields stay the same. Windows repeats the open on
every operation to check sharing restrictions.

A read can accept a newer version of the same file. A write needs the
version accepted for writing. Reading an externally edited file doesn't
give permission to apply edits calculated from an older version. An
explicit refresh accepts the current file and forces the next nonempty
write to rebuild the backup. This covers same-size changes made within
one timestamp tick, which metadata alone can miss.

A mutex serializes operations within each library copy. Workers cooperate
on the operation that holds it.

- **POSIX** uses open-file-description locks for file data. The process
  has one `SIGBUS` handler, so multiple embedded copies also take `flock`
  on a shared lock file. This serializes nonempty operations even on
  unrelated files. The lock file must keep its name and inode until all
  copies shut down. The library can retain the source mapping after a
  write and use `mprotect` to give read callbacks a read-only view.
- **Windows** uses `LockFileEx` and structured exception handling. The
  library can retain an idle read mapping when the filesystem grants an
  opportunistic lock. A conflicting open breaks the lock so the library
  can release the mapping. If the lock isn't available, the library
  releases the view at the end of the read. It releases write views after
  the operation.

## Scheduling reads

The calling thread is one of the participants. The executor uses the
smaller of the requested thread count and the number of jobs. With one
participant it walks the batch in order without taking a mutex per job.

With several participants, each gets one callback first. The remaining
work comes from an atomic index. `read_chunk_size` uses integer division
to calculate `jobs / participants / 8`, with a minimum of 1 and a maximum
of 64 callbacks per claim. For example, 512 jobs on four threads start
with four individual callbacks, then use groups of up to 16.

Workers and their fault recovery state are allocated on demand. Growing
the pool replaces the table of pointers while keeping the workers at
stable addresses. A failed expansion rolls back the new workers before
any read callbacks run. The existing workers stay available if rollback
succeeds. Shutdown joins idle workers and resets the executor.

## Planning edits

`plan_edits` checks the bounds and order of edits together. A piece of
the plan describes a destination range and where its bytes come from.
Unchanged bytes already at the right offset need no copy when the
backup is current.

Take the [record example](README.md#change-the-name-and-the-flag-in-one-batch).
The input is 24 bytes and the result is 26 bytes. Ranges below include
the first offset and exclude the last.

| Destination in the backup | Where the bytes come from |
| --- | --- |
| `[0, 11)` | Unchanged prefix. Copy from the source only when rebuilding. |
| `[11, 16)` | Five inserted bytes, `Alice`. |
| `[16, 24)` | Original bytes `[14, 22)`, the newline and `active=`. |
| `[24, 25)` | The overwrite at original offset 22, now `1`. |
| `[25, 26)` | The original final newline at offset 23. |

There is no need to move the tail of the source for each insert or
erase. The original stays readable while the library builds the result
in the backup. Once the backup is ready, the library can copy the
changed ranges straight back.

Sorted, disjoint overwrites need one piece per edit. Ordered mixed edits
also need space for the original bytes that shift. Once the first pass
confirms the edits are disjoint and in order, the planner can skip further
overlap checks. It tracks the output size and piece count locally until
the last piece fits.

For unordered edits, the planner sorts an array of submission indices.
It uses stable insertion sort below 64 edits and stable radix sort from
64 onward. If the sorted edits overlap, it discards the partial plan and
uses spare index storage for a heap that tracks the most recent active
overwrite. Inserts at the same offset keep their order.

Each open file can keep up to 1 MiB of planning memory until close.
Larger plans use temporary storage that the operation releases on return.
This memory belongs to the file, independently of the batch's `reuse` flag.

## Writing the backup and source

1. **Prepare the backup.** On the first write, create the backup or
   prepare a temporary sibling if a regular, single-link backup already
   exists. Lock and check the destination. Resize the staging file to the
   final length before copying. A fresh or invalidated image needs the
   unchanged bytes too. On later writes, a synchronized backup already
   has them.
2. **Confirm the backup.** Flush the modified mapping and sync the file.
   When replacing an existing backup, recheck the source and both backup
   names before replacing the old file. On POSIX, sync the backup directory
   after creating or replacing the backup. Check the resulting file.
3. **Update the source.** Grow it first if necessary. Copy the planned
   ranges from the confirmed backup. The serial copy combines adjacent
   ranges. Flush the changed pages, then shorten the file if necessary
   and sync the source.
4. **Finish.** Check the source and release locks and fault guards.
   A cleanup failure after a confirmed write is reported separately so
   callers know the edit already happened.

`flush_publication` issues one view flush covering the first through
last changed pages for each modified mapping. Two changes far apart can
therefore include unchanged pages between them. A pure truncation can
skip the view flush and still sync the file. POSIX uses `msync(MS_SYNC)`
and `fsync`. Windows uses `FlushViewOfFile`, updates the modification time
and calls `FlushFileBuffers`.

### When copying uses more than one thread

`prepare_copies` checks the destination span first. It must cover at
least 256 pages. The planner can then split the work between the caller
and three workers if either condition holds.

- The plan copies at least 16 MiB.
- The plan has at least 256 pieces touching at least 256 distinct pages,
  with an average of less than half a page of data per touched page.

The partitions balance bytes copied and have disjoint destinations.
A full backup rebuild runs on the caller. Copying from the confirmed
backup to the source can still use workers. If worker startup fails
and rollback succeeds, the caller does the copies. If rollback itself
fails, execution stops before staging with `MAPPED_FILE_INVALID_STATE`
and the executor rejects further operations.

### Atomic overwrites

The library tries a naturally aligned 4-byte word, then an 8-byte word.
The entire word must fit in the file and the patch must fit in that word.
It preserves the neighboring bytes, stores the patched word atomically
in the backup, confirms the backup and then stores the word atomically
in the source. Both stores run on the caller.

## Fault handling

On POSIX, the library keeps the code containing its `SIGBUS` handler
loaded for the life of the process. It installs the handler for the
operation and restores the previous handler before releasing the shared
lock. An incompatible existing handler prevents execution. If restoration
fails, the executor stops accepting operations and other copies can block
on the lock. Restart the host in that case.

A fault can jump out of a callback and its helpers. The executor stops
handing out work, waits for active workers and retires the affected
mapping. A read with retries left can start over after an actual mapped
fault or a detected version change on the same file. It revalidates the
file first. Callback errors, file replacement and cleanup failures end
the attempt without replay. Writes never replay.

## What an interruption can leave behind

- **While replacing an existing backup**, the old file stays at its
  path until the replacement is ready. An interruption before the rename
  can leave a `.mfio-*.tmp` sibling. A failed build or rename preserves
  the old backup.
- **While creating or reusing a backup in place**, the backup can be
  incomplete. The library waits for backup confirmation before changing
  the source.
- **While updating the source**, the confirmed backup contains the
  intended result. The source may already have changed size or received
  some of the bytes. A failed staging session needs a close and reopen
  after inspection. If cleanup fails too, the write returns the original
  error and close reports the backup cleanup problem even with `false`.

Refresh refuses to accept a source that aliases the owned backup while
the backup still has its own name. If a healthy backup has been moved
to the source path, refresh releases the old staging handle so the next
write can create a separate backup.

On a request to delete the backup, close verifies its name and version
and checks the source identity, size and modification time against the
last confirmed write. An explicit refresh prevents deletion until the
next confirmed write, even when those values match.

The [interruption tests](tests/commit_interruption.py) stop a process at
specific points and check the resulting bytes. They don't simulate power
loss. There is no on-disk marker that identifies the last completed step.
See the [recovery table](README.md#what-to-do-when-a-call-fails) before
deciding which file to keep.

## Compiler settings

The CMake target uses C23 and enables native extensions where needed.
With Clang outside CMake, use `-O3 -flto` when compiling and linking both
translation units if you want cross-file inlining. Separate compilation
also works. Linux Clang consumers of an optimized bitcode archive need
a matching linker plugin.

On Windows the CMake target passes the asynchronous exception flags to
Clang for both the library and its callers. MSVC 19.44 uses its latest
C mode with a compatibility definition for `nullptr`. C23 compilers use
the language keyword. Rebuild callers when updating from a header that
predates the `reuse` field in the public batch types.
