# Mapped file I/O cheat sheet

Include `<mapped_file_io.hpp>` and link `mapped_file_io::mapped_file_io`.
The examples below use paths supplied by the caller. Each callback defines how to
interpret the bytes. See the [integration guide](README.md) for
toolchain and linkage requirements.

## Calls

`file` is a `std::string_view` path on either platform. POSIX additionally accepts
a borrowed `int` original or backup descriptor.
Every submission returns `std::error_code` and is `noexcept`; zero means success.

| Operation | Call |
| --- | --- |
| Queue a read callback | `reads.add(callback, arguments...)` |
| Execute reads | `run(file, reads)` |
| Hint that callbacks are compute-heavy | `run(file, reads, ReadHint::compute_heavy)` |
| Queue overwrite | `writes.overwrite(offset, bytes)` |
| Queue insert | `writes.insert(offset, bytes)` |
| Queue erase | `writes.erase(offset, length)` |
| Execute edits without backup | `run(file, writes)` |
| Execute edits with backup pathname | `run(file, writes, backup_path)` |
| Execute edits with backup descriptor (POSIX) | `run(file, writes, backup_fd)` |
| Request failure details, without backup | `run(file, writes, {}, &failure)` |
| Request failure details, with backup | `run(file, writes, backup_path, &failure)` |
| Immediate atomic overwrite | `atomic_overwrite(file, bytes, offset)` |

Offsets are `std::int64_t`; lengths are `std::size_t`.
`MappedFileBytes` is `std::span<const std::byte>`.
Append methods return `void`: errors are stored in the batch and returned by `run()`
before any work. There is no bind step. `run()` waits for completion, although
independent work may run on internal worker threads.

## Read into an output variable

This standalone program reads the first byte of the file named on the command
line. The CMake target supplies the include path.

```cpp
#include <mapped_file_io.hpp>
#include <cstdio>

using namespace mapped_file_io;

std::error_code read_first_byte(MappedFileBytes bytes, std::byte &output) noexcept {
    if (bytes.empty()) return FileError::unexpected_eof;
    output = bytes.front();
    return {};
}

std::error_code read_example(std::string_view path, std::byte &output) noexcept {
    std::byte result{};
    ReadBatch reads;
    reads.add(read_first_byte, result);
    if (const auto error = run(path, reads)) return error;
    output = result;
    return {};
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    std::byte first{};
    if (auto error = read_example(argv[1], first)) {
        std::fprintf(stderr, "%s\n", error.message().c_str());
        return 1;
    }
    std::printf("%02X\n", std::to_integer<unsigned>(first));
    return 0;
}
```

Callbacks must be `noexcept`, return `std::error_code`, and be replay-safe.
Use signal-safe operations apart from the read-output allocation described below.
Keep local RAII resources out of the path a fault can jump over. Do not retain
the mapped span or call back into file I/O from the callback.

For a count-prefixed result, pass an output owner by reference. Copy and validate
the count first. Between mapped loads you may allocate, replace, or release the
owner's array using only ordinary memory. Finish the ownership update before
reading the next mapped byte. Report allocation failure as an error.

For example, if a fault occurs after the first of 38 entries, the owner still
holds that array. On retry, reread the count. If it is still 38, reuse the array
and overwrite all 38 entries starting with the first. If the count changed,
adjust the storage and fill the new result. A zero count clears the result.
Consume the output only after `run` succeeds.

Pass owning objects by reference; by-value arguments must have trivial copy
construction and destruction. Independent callbacks can run concurrently: use
separate outputs, and place dependent steps inside one callback.

## Edit with a backup

```cpp
std::error_code write_example(std::string_view path, std::string_view backup_path,
                              MappedFileBytes replacement, WriteFailure &failure) noexcept {
    WriteBatch writes;
    writes.overwrite(0, replacement);
    return run(path, writes, backup_path, &failure);
}
```

Windows requires an NTFS backup destination. On POSIX a caller may instead supply
open descriptors for the original and backup.

```cpp
std::error_code write_example(int fd, int backup_fd,
                              MappedFileBytes replacement,
                              WriteFailure &failure) noexcept {
    WriteBatch writes;
    writes.overwrite(0, replacement);
    return run(fd, writes, backup_fd, &failure);
}
```

Use an `O_RDWR` original descriptor. A backup descriptor may be `O_WRONLY` or
`O_RDWR`, must refer to a different regular file, and may have its old contents
replaced. Neither descriptor may have `O_APPEND`. Keep both open and their flags
stable until return. The library does not close them or change their file position.

A backup pathname must not already exist. Relative backup paths resolve beside the
original; for an fd original this requires an available OS pathname hint. An
absolute backup path does not require that hint.

The complete backup is copied, flushed and verified before changing the original.
If backup creation fails, the original is untouched. Once backup succeeds, it stays
intact if editing the original fails. Normal writes are not whole-batch atomic.

All offsets in a mixed edit refer to the original file.

```cpp
WriteBatch writes;
writes.overwrite(0, replacement);
writes.insert(4, insertion);
writes.erase(8, 2);
std::error_code error = run(path, writes);
```

This example requires an original of at least 10 bytes. Payload spans borrow the
caller's storage and must remain valid and stable until `run()` returns.

## Atomic overwrite

```cpp
std::error_code atomic_example(std::string_view path, std::uint32_t value) noexcept {
    const auto bytes = std::as_bytes(std::span<const std::uint32_t>(&value, 1));
    return atomic_overwrite(path, bytes, 0);
}
```

Atomic overwrite runs immediately, outside both batches. The payload must fit in
one aligned 4- or 8-byte word supported by the lock-free atomic implementation.
Neighboring bytes are preserved; near EOF the file may grow to the enclosing word
boundary. This is memory atomicity, not power-loss atomicity. An error after the
store does not undo it. There is no backup or `WriteFailure*` argument here.

## Errors and reuse

```cpp
WriteFailure failure;
std::error_code error = run(path, writes, {}, &failure);
if (error == FileError::partial_write) {
    // The original may have changed. Inspect failure and the backup before retrying.
}
// Outside a guarded callback, error.message() gives a readable description.
```

Both batch types support `reserve(count)`, `error()`, `requests()` and `clear()`.
`ReadBatch` is movable but not copyable. `WriteBatch` is copyable and movable; copying
it still borrows the same payload bytes. Neither type executes work on destruction.

`run()` leaves requests intact on success and failure. Call `clear()` before filling
a new batch; it removes requests and resets the sticky error while retaining
capacity. Re-running insert/erase jobs can apply the edits again. Do not mutate,
move or destroy a batch during execution. Keep callback arguments and outputs alive
until return, and only consume outputs after overall success.
