# Mapped file I/O

A C23 library for reading and editing memory-mapped files on 64-bit Linux,
macOS, Windows and Android.

Queue your reads in one batch and run them on one or more threads.
You can also batch overwrites, inserts and erases.

**All edits in a batch use the offsets in the original file.** If you
insert 20 bytes at the beginning and want to change a byte that was at
offset 100, you still pass 100. The library takes care of moving it.

For reads, you only need the file path. For writes, you also need a
backup path. **The backup contains the file with your changes applied.**
The library finishes that copy before it starts changing the original.

[Example](#read-and-edit-a-file) · [API reference](#api-reference) ·
[Backups and recovery](#backups-and-recovery) · [Implementation](IMPLEMENTATION.md)

## Add it to your project

Compile [mapped_file_io.c](mapped_file_io.c) and include [mapped_file_io.h](mapped_file_io.h).
If you use CMake 3.21 or later, put this repo in `mapped-file-io` and add
these lines after you define your executable.

```cmake
add_subdirectory(mapped-file-io)
target_link_libraries(my_app PRIVATE mapped_file_io)
mapped_file_io_enable_inlining(my_app)  # Optional
```

The last line lets the compiler inline calls across the library boundary
in Release and RelWithDebInfo builds when it supports link-time optimization.
See [compiler settings](IMPLEMENTATION.md#compiler-settings) if you build without CMake.

## Open and close a file

- **Read only** — `mapped_file_open(&file, path, nullptr)`. You don't need a backup.
- **Read and write** — `mapped_file_open(&file, path, "record.bak")`.
  Here, the library puts `record.bak` in the same directory as the source.
  You can also give it an absolute path to another directory.
  Opening the file and reading it leave the backup alone.
- **Close** — `mapped_file_close(file, false)` keeps the backup.
  Pass `true` to ask the library to [delete it if it's safe](#backups-and-recovery).
  Wait for everyone using the file to finish before closing it. Even if
  cleanup fails, you're done with that handle.

If you're going to edit the same file several times, keep it open. The
first write builds the backup. Later writes can reuse it. Closing and
reopening the file means building it again on the next write.

On POSIX, configure the executor once before you run a batch. The example
below assumes the process has one copy of the library. If you have several
plugins that each include it, use a [shared lock file](#threading-and-plugins).
Windows needs no setup.

## Read and edit a file

Save the three C blocks below in order as `example.c`. Run it in a scratch
directory. It edits `record.txt` and can replace `record.bak`.

Create the sample with LF line endings so the offsets match.

```sh
printf 'id=42\nname=Bob\nactive=0\n' > record.txt
```

### Read three fields in one batch

Each callback gets a pointer to the start of the file and the file size.
Here we use the same callback three times, each time with a different
offset, byte count and output buffer.

```c
#include "mapped_file_io.h"
#include <stdio.h>
#include <string.h>

static mapped_file_status read_field(const uint8_t *data, size_t size,
                                     size_t offset, size_t count, char *out)
{
    if (offset > size || count > size - offset)
        return MAPPED_FILE_INVALID_ARGUMENT;

    if (count) memcpy(out, data + offset, count);
    out[count] = '\0';
    return MAPPED_FILE_OK;
}

MAPPED_READ_DEFINE_CALLBACK(read_field, (size_t, offset), (size_t, count), (char *, out));

static mapped_file_status read_record(mapped_file *file)
{
    char id[3], name[4], active[2];
    mapped_read_batch reads = {0};

    MAPPED_READ_BATCH_ADD_CALLBACK(&reads, read_field,  3, 2, id);
    MAPPED_READ_BATCH_ADD_CALLBACK(&reads, read_field, 11, 3, name);
    MAPPED_READ_BATCH_ADD_CALLBACK(&reads, read_field, 22, 1, active);

    mapped_file_status status = mapped_file_execute_read_batch(file, &reads, 0, 1);
    if (status) return status;

    printf("id=%s name=%s active=%s\n", id, name, active);
    // The edit below assumes the original sample layout.
    if (strcmp(id, "42") || strcmp(name, "Bob") || strcmp(active, "0"))
        return MAPPED_FILE_INVALID_ARGUMENT;
    return MAPPED_FILE_OK;
}
```

The last two arguments are `max_retries` and `thread_count`. Here we
make one attempt and run all three callbacks on the calling thread.
For these tiny fields, there's little work to split between threads.

Why check just the result of `execute`? If any add or reserve fails, the
batch remembers the first error. Executing it returns that error without
running any of the jobs. You can also check each call as you go.

### Change the name and the flag in one batch

`Bob` starts at byte 11. The `0` in `active=0` is at byte 22.
Replacing three bytes with five shifts the flag by two bytes. Its offset
in this batch is still **22**.

```c
static mapped_file_status update_record(mapped_file *file)
{
    mapped_edit_batch edits = {0};

    mapped_edit_batch_add_erase(&edits, 11, 3);
    mapped_edit_batch_add_insert(&edits, 11, "Alice", 5);
    mapped_edit_batch_add_overwrite(&edits, 22, "1", 1);

    return mapped_file_execute_edit_batch(file, &edits);
}
```

An erase removes only bytes from the original file. It can't remove the
`Alice` we just queued. If you insert several things at the same offset,
they appear in the order you added them. If overwrites overlap, the last
one wins for each byte that survives.

### Run it

```c
int main(void)
{
    mapped_file *file = nullptr;
    mapped_file_status status = mapped_file_executor_set_single_instance();
    if (status) return status;

    status = mapped_file_open(&file, "record.txt", "record.bak");
    if (!status) {
        status = read_record(file);
        if (!status) status = update_record(file);

        mapped_file_status closed = mapped_file_close(file, false);
        if (!status) status = closed;
    }

    mapped_file_status stopped = mapped_file_executor_shutdown();
    return status ? status : stopped;
}
```

For example, with Clang on macOS or Linux, set `lib` to the checkout path.

```sh
lib=/path/to/mapped-file-io
clang -std=gnu23 -O2 -I"$lib" example.c "$lib/mapped_file_io.c" -pthread -ldl -o example
./example
cat record.txt
cmp record.txt record.bak
```

The program prints `id=42 name=Bob active=0`. After the write, both
`record.txt` and `record.bak` contain the following text.

```text
id=42
name=Alice
active=1
```

The flag is now at byte 24. **The next batch uses the new offsets.**
Recreate the original sample before running this example again.

## Reuse a batch or reserve space

Start with `{0}` if you're going to run a batch once. If you're reading
records in a loop, set `.reuse = true` and declare the batch outside the
loop. You can add the next set of jobs as soon as execution returns.

| Operation | `{0}` | `{.reuse = true}` |
| --- | --- | --- |
| Execute, even on failure | Clears jobs and errors, releases memory | Clears jobs and errors, keeps memory |
| Clear | Drops jobs and errors, keeps memory | Same |
| Free | Releases memory and resets the batch | Same, including resetting `reuse` to `false` |

Both kinds of batch grow automatically. Reserve space if you already
know how many jobs you're adding. The counts are **additional** to
whatever you've already queued.

- For reads, count the bytes in the callback arguments. The size of
  the file and the output buffers don't count. For a typed callback named
  `read_field`, the macro defines `mapped_read_args_read_field`. Use
  `sizeof` on that type to get the argument size for one job. A callback
  with no extra arguments needs zero argument bytes.
- For edits, add up the bytes you're inserting and overwriting. Erases
  take no payload. The example above needs three edits and six bytes,
  so you could call `mapped_edit_batch_reserve(&edits, 3, 6)` before
  the first add.

Here's how to read a two-byte ID from each of several fixed-size records
in groups of up to 64. This example uses `read_field` from above. Each
record is 24 bytes, with the ID at offset 3. The caller provides one
three-byte output buffer per record.

```c
mapped_file_status read_ids(mapped_file *file, size_t count, char ids[][3])
{
    if (count > SIZE_MAX / 24) return MAPPED_FILE_INVALID_ARGUMENT;
    mapped_read_batch reads = {.reuse = true};
    mapped_file_status status = mapped_read_batch_reserve(
        &reads, 64, 64 * sizeof(mapped_read_args_read_field));

    for (size_t first = 0; first < count && !status; ) {
        size_t n = count - first;
        if (n > 64) n = 64;
        for (size_t i = first; i < first + n; ++i)
            MAPPED_READ_BATCH_ADD_CALLBACK(&reads, read_field, 24 * i + 3, 2, ids[i]);

        status = mapped_file_execute_read_batch(file, &reads, 0, 1);
        first += n;
    }
    mapped_read_batch_free(&reads);
    return status;
}
```

Free a reusable batch when you're done with it. Also free a one-shot
batch if you stop before executing it. Closing a file doesn't free your
batches. Pass batches by address, don't copy them, and leave them alone
while they're running.

## API reference

See [mapped_file_io.h](mapped_file_io.h) for the exact C declarations.
Functions return `mapped_file_status` unless the table says otherwise.
`MAPPED_FILE_OK` is zero.

### Files and executor

| Call | What it does |
| --- | --- |
| `mapped_file_open(&file, path, backup_path)` | Opens an existing file and copies the paths. Pass `nullptr` for read-only access. |
| `mapped_file_refresh(file)` | Accepts the file currently at the source path after you've checked it. Recalculate your offsets. A read-only handle stays read-only. |
| `mapped_file_close(file, delete_backup)` | Closes the handle. Pass `false` to keep the backup. |
| `mapped_file_executor_set_single_instance()` | Use this when the process has one copy of the library. |
| `mapped_file_executor_set_lock_path(path)` | Gives multiple copies of the library a common lock file on POSIX. |
| `mapped_file_executor_shutdown()` | Joins the workers and resets the configuration. Wait for all calls to finish first. |

### Reads

| Call | What it does |
| --- | --- |
| `MAPPED_READ_DEFINE_CALLBACK(fn, (type, name), ...)` | Defines the typed adapter at file scope. List only the extra arguments, up to 16. |
| `MAPPED_READ_BATCH_ADD_CALLBACK(&reads, fn, ...)` | Queues the callback and copies its arguments. Each expression is evaluated once. |
| `mapped_read_batch_add_raw(&reads, fn, args, arg_bytes)` | Copies a block of argument bytes. Use `nullptr, 0` for no arguments. |
| `mapped_read_batch_reserve(&reads, jobs, arg_bytes)` | Reserves space without queuing callbacks. For raw callbacks, sum the argument sizes without padding between records. |
| `mapped_read_batch_size(&reads)` | Returns the number of successfully queued callbacks as `size_t`. |
| `mapped_read_batch_clear(&reads)` | Discards pending reads and errors. Returns `void`. |
| `mapped_read_batch_free(&reads)` | Releases the allocation and resets the batch. Returns `void`. |
| `mapped_file_execute_read_batch(file, &reads, max_retries, thread_count)` | Runs the callbacks and waits for them to finish. Use `0, 1` for one attempt on the calling thread. |

### Edits

| Call | What it does |
| --- | --- |
| `mapped_edit_batch_add_overwrite(&edits, offset, source, count)` | Replaces `count` original bytes without changing the file size. |
| `mapped_edit_batch_add_insert(&edits, offset, source, count)` | Inserts bytes before the original byte at `offset`. Use the original file size to append. |
| `mapped_edit_batch_add_erase(&edits, offset, count)` | Removes `count` original bytes starting at `offset`. |
| `mapped_edit_batch_reserve(&edits, edits_to_add, payload_bytes)` | Reserves space without adding edits. |
| `mapped_edit_batch_size(&edits)` | Returns the number of successfully queued edits as `size_t`. Zero-length edits don't count. |
| `mapped_edit_batch_clear(&edits)` | Discards pending edits and errors. Returns `void`. |
| `mapped_edit_batch_free(&edits)` | Releases the allocation and resets the batch. Returns `void`. |
| `mapped_file_execute_edit_batch(file, &edits)` | Checks the edits against the original file and applies them in one batch. |
| `mapped_file_execute_atomic_overwrite(file, offset, source, count)` | Writes a small patch immediately. The patch must fit inside one supported, naturally aligned 4- or 8-byte word entirely within the file. |

Offsets start at zero. Inserts and overwrites copy your bytes when you
queue them. You can reuse the input buffer right away. The atomic call
preserves the other bytes in the word. It makes two separate atomic
stores, one to the backup and then one to the source.

### Callback arguments and retries

A typed callback returns `mapped_file_status`. Its first two parameters
are `const uint8_t *data` and `size_t size`. For an empty file you get
`nullptr` and `0`. You choose the remaining
parameters. For example, the output buffer passed to `read_field` needs
room for `count` bytes and a terminating zero.

The batch copies the arguments you pass in. If you pass a pointer, you
still own what it points to. Keep that memory alive until execution
returns. The mapped pointer `data` is valid only inside the callback.

For raw callbacks, `args` can be unaligned. **Use `memcpy` before accessing
it as a struct or scalar.** The typed macros already do this for you.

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

mapped_file_status queue_length(mapped_read_batch *reads, size_t *out)
{
    length_args args = {.out = out};
    return mapped_read_batch_add_raw(reads, raw_length, &args, sizeof args);
}
```

If a mapped access faults or the same file changes during a read, the
library can retry the **whole batch**. A `max_retries` of 1 allows two
attempts. A callback returning an error stops the read without a retry.
Only the library can report guard, backup and write failures. Returning
one of those statuses from a callback gives `MAPPED_FILE_INVALID_ARGUMENT`.

A fault can stop a callback before it reaches its cleanup code. Allocate
what you need before execution and clean up afterward. Write each result
from scratch on every attempt. Only use the results if the batch succeeds.
If you enable retries, make sure it's safe to repeat any side effects.

## Backups and recovery

**If you need the old version, save it separately.** After a successful
write, the backup and the source both contain the new version. The first
nonempty write can replace an existing backup. Move any backup you want
to keep before that write.

Give each file its own backup path. Keep the directory and name stable
while the file is open. Use a new path or a regular file with one link.
Don't use the source, the executor lock file, a symlink or a directory.
Replacing an existing backup needs room for both copies.

`mapped_file_close(file, true)` only deletes a backup this handle owns
and can verify against the last confirmed write. If the source changes
or you call `mapped_file_refresh`, another write has to succeed before
the backup can be deleted. A failed write that started building the backup
leaves it in place. Always check the close result.

If another program edits the file, inspect it and call `mapped_file_refresh`
before writing again. Recalculate offsets even if a read succeeded.
An external edit can leave both the size and timestamp unchanged.
After a refresh, the next write rebuilds the backup even in that case.

On POSIX, a handle can reuse a [previous access check](IMPLEMENTATION.md#locking-and-mapping-lifetime).
If your application changes supplementary groups or access policy, close
and reopen the file before continuing. Those changes can be invisible to
the library.

### What to do when a call fails

If a write fails while building the backup or updating the source, call
`mapped_file_close(file, false)` and inspect both files. If the write
stopped before the library confirmed the backup, it may contain only part
of the new data. Once confirmed, the backup holds the intended result
even if updating the source fails. **Don't blindly
retry a write.** An insert could happen twice.

| Status | What to do |
| --- | --- |
| `MAPPED_FILE_CHANGED` | Check what changed. Refresh and rebuild the edit batch using the current file. |
| `MAPPED_FILE_REPLACED` | The path no longer identifies the open file. Check the replacement before refreshing or reopening. |
| `MAPPED_FILE_BACKUP_FAILED` | Check the backup path, permissions and free space. If staging began, close and inspect both files before reopening. |
| `MAPPED_FILE_BACKUP_CLEANUP_FAILED` | Check the backup and any `.mfio-*.tmp` file beside it. If close returned this error, the handle is already gone. |
| `MAPPED_FILE_PARTIAL_WRITE` | Some changes reached the source and some remain. Keep the backup and inspect both files. |
| `MAPPED_FILE_WRITE_UNCONFIRMED` | The library couldn't confirm what reached the source. Inspect both files before deciding which to keep. |
| `MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED` | The write succeeded but cleanup failed. Don't repeat the write. Keep the backup and check the [guard failure notes](IMPLEMENTATION.md#fault-handling). |
| `MAPPED_FILE_FAULT` | A mapped access failed. Discard read results and check the file before retrying. |
| `MAPPED_FILE_GUARD_FAILED` | Check the executor setup and signal handler. Restart the host if restoring the handler failed. |
| `MAPPED_FILE_INVALID_STATE` | Check the executor setup, handle mode and previous errors. A read-only handle needs reopening with a backup path to allow edits. |
| `MAPPED_FILE_INVALID_ARGUMENT` | Check paths, offsets, lengths, callback arguments and thread count. |
| `MAPPED_FILE_NESTED` | Move the nested library call outside the callback. |
| `MAPPED_FILE_UNSUPPORTED` | Check platform support for the requested operation, including the atomic word size. |
| `MAPPED_FILE_OUT_OF_MEMORY` | Check the requested capacity and batch size. Clear or free a failed batch before adding more work. |
| `MAPPED_FILE_IO_ERROR` | For a native failure, read `errno` or `GetLastError()` immediately, before cleanup changes it. |

Writes never retry automatically. There is no persistent commit marker
or guarantee against power loss. See [how the backup is written](IMPLEMENTATION.md#writing-the-backup-and-source)
for the order of operations and what an interruption can leave behind.

## Threading and plugins

`thread_count` includes the calling thread and must be at least 1. With
one thread, callbacks run in submission order. With more threads they
can run concurrently, so give each job its own output or coordinate access
outside the callbacks. Only one operation at a time runs per library copy.

Inside a callback, don't enter the executor, wait for another job or hold
locks across mapped accesses. Don't change signal masks or cancellation
state, exit the thread or jump out of the callback.

If several plugins each link their own copy of the library on POSIX, call
`mapped_file_executor_set_lock_path(path)` in each copy with the same
absolute path to an empty file in a private directory. The library creates
it if needed. Don't rename, replace or remove it until all copies shut down.
Keep each handle and batch in the library copy that created it.

Don't call the executor from loader callbacks. Before unloading a plugin,
wait for its calls to finish and call `mapped_file_executor_shutdown()`.
Shut down before changing executor modes or lock paths. After `fork()`,
call `exec()` before using the library in the child.

POSIX filesystems must support open-file-description locks. Other writers
have to cooperate with those locks. See [locking and mapping lifetime](IMPLEMENTATION.md#locking-and-mapping-lifetime)
for the platform differences.

## Testing

```sh
cmake -S . -B build-mfio -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang
cmake --build build-mfio --parallel
ctest --test-dir build-mfio --output-on-failure
```

Standalone test builds treat warnings as errors by default. Use separate
build directories with `-DMAPPED_FILE_IO_SANITIZER=address,undefined` or
`-DMAPPED_FILE_IO_SANITIZER=thread`. Run ThreadSanitizer on macOS and Linux.
The Nomad test script defaults to strict and ASan + UBSan builds. For a line and
branch report, run `sh tests/coverage.sh build-mfio-coverage`
with matching Clang and LLVM tools in a fresh directory.

GitHub Actions covers Intel Macs, Linux, Windows and the Android build.

<details>
<summary>Run all three macOS ARM64 profiles locally</summary>

Run this from the repository root on Apple silicon. Each profile builds
in its own directory.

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

</details>

See [platform validation and test options](tests/FINAL_VALIDATION.md)
for the compiler matrix, coverage, Android instructions and limitations.

## Benchmarks

[See the timings by OS, CPU and filesystem](benchmarks/results/README.md).
The tables separate flush time and compare keeping a file open with
reopening it for every request. Android 11 results cover both the direct
F2FS path and the FUSE path on the same RK3566 device.

The [portable benchmark](benchmarks/README.md) compares standard buffered
I/O and mapped batches with automatic growth, reservation and reuse. It
reports explicit synchronization separately and checks each result.
