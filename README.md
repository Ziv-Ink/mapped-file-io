# Mapped File I/O

A C23 library for synchronous, path-based file access on Windows and POSIX.
Include `mapped_file_io.h` and link the CMake target `mapped_file_io`. The
process-wide pool shares mappings by file identity across participating plugins.
Each file permits multiple readers or one writer. A queued writer has priority
over new readers. Scopes cannot nest on the same thread.

## Read and edit

```c
#include "mapped_file_io.h"
#include <stdio.h>

mapped_file_status first_byte(const char *path, uint8_t *out)
{
    mapped_file_status status;
    volatile uint8_t value;
    MAPPED_FILE_READ(path, bytes, size, 1, status) {
        value = size ? bytes[0] : 0;
    } ON_ERROR {
        value = 0;
    }
    if (status == MAPPED_FILE_OK) {
        *out = value;
    }
    return status;
}

mapped_file_status replace_first_byte(const char *path, uint8_t value)
{
    mapped_file_status status;
    MAPPED_FILE_WRITE(path, status) {
        mapped_file_overwrite(0, &value, 1);
    } END_WRITE;
    if (status) {
        fprintf(stderr, "Write failed for %s (status %d)\n", path, (int)status);
    }
    return status;
}
```

A write scope acquires an exclusive whole-file OS lock and holds it through
flush and final validation. Linux and Android use open-file-description locks,
macOS uses `flock`, and Windows uses `LockFileEx`. POSIX locks are advisory.
Read scopes coordinate within the process.
Each scope attempt opens the path with the requested access before reusing a
mapping. If a cached path now points to a different file, the attempt reports
`MAPPED_FILE_CHANGED` before entering the scope body.

Queue overwrites, inserts, and erases using offsets in the original file.
The scope copies payloads when queued. Inserts at one offset keep their call
order, erases remove original bytes, and the last overwrite of a surviving
byte wins. At `END_WRITE;` the writer applies the batch, resizing at most
once. A top-level `break` or `continue` also commits. On Windows, a native
exception that unwinds out of the write body discards the queued edits and
releases the lock. Check `status` after the scope.
Recording or planning errors discard all edits. A failure after
the file may have changed returns `MAPPED_FILE_PARTIAL_WRITE`.

The read scope takes the path, names for its read-only byte pointer and size,
a retry budget, and a status output.
A budget of zero runs one attempt. A mapped-page fault or an explicit
`RETRY(error)` can restart a replay-safe body within the budget. `EXIT(error)`
ends the attempt without requesting a retry. Both take a non-OK status.

`ON_ERROR` runs once per failed attempt after the library releases its
resources, including when opening the file fails. Success skips the hook.
Reset tentative results in the hook and publish them after checking the
final status. For an I/O error, inspect `errno` on POSIX or `GetLastError()`
on Windows. Finalization failures can override a requested exit status.

Keep resources that require cleanup outside the guarded body. Use the scope
exits for early failure and place outward jumps and returns after the scope.
On POSIX, an automatic local modified after the checkpoint needs `volatile`
if you read it after a mapping fault, `EXIT`, or `RETRY` before reassigning it.

For one pre-edit backup per write scope, supply a third argument, for example
`MAPPED_FILE_WRITE(path, status, "before.bin")`. Relative
backup paths resolve beside the source. The library creates, flushes, and
verifies the copy before entering the body. An existing destination causes
entry to fail. POSIX also requires a successful `fsync` on the directory in
which the backup was created, after flushing the copy and before entering
the writer body. A directory-sync failure leaves the original untouched.
A failed or interrupted copy may leave an incomplete backup. Inspect it and
remove it or choose a different backup path before retrying.

Use `mapped_file_atomic_overwrite` outside a scope for a patch that fits in
one naturally aligned 4- or 8-byte word. `MAPPED_FILE_WRITE_UNCONFIRMED`
means the store may have happened and the save could not be confirmed.
See [the public header](mapped_file_io.h) for status codes, early returns,
borrowed-pointer lifetimes, and signal requirements.

## Build and test

Use a C23 compiler. On Windows use clang-cl with the Windows SDK and the
MSVC build environment. CMake propagates the exception-handling options to
callers. On POSIX, enable POSIX signal and pthread declarations. The library
consists of `mapped_file_io.c` and `mapped_file_io.h`. The files under
`tests/` are used by the test suite.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

### Maintainer checks

Standalone test builds compile the library, test programs, and plugin copies with
strict warnings as errors. The C profile includes shadowing, conversions, format
strings, casts, and compiler-specific diagnostics. clang-cl uses `/W4 /WX -Wshadow`.
For a consumer build with `add_subdirectory`, these options stay private to standalone testing.

For the address and undefined-behavior checks, use a separate build directory:

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DMAPPED_FILE_IO_SANITIZER=address,undefined
cmake --build build-asan --config Debug
ctest --test-dir build-asan -C Debug --output-on-failure --no-tests=error
```

The default sanitizer is `none`. Select `undefined`, `address`, `thread`, `leak`,
or `memory` to run a diagnostic separately on a toolchain with that runtime.
MemorySanitizer requires Linux Clang. On Linux, both MemorySanitizer and
standalone LeakSanitizer run plugin tests in an instrumented C host. The
embedded Python host used by other sanitizer profiles requires Python
development libraries so it can load the runtime before opening the plugins.
On Linux, ASan checks for plugin leaks before Python shuts down, with Python
using the system allocator. The native fault tests need SIGBUS available to
the library. CTest configures this for POSIX. Use `ASAN_OPTIONS=handle_sigbus=0`
when running an Android ASan binary directly.

On Windows, use an x64 Visual Studio developer shell with clang-cl. Both
`address` and `undefined` run the standard suite in CI. The VHD tests require
`-DMAPPED_FILE_IO_TEST_VHD=ON` and an elevated shell.
The Linux GCC and Clang ThreadSanitizer jobs include `in_edit_faults`, which
truncates a mapped file during an edit and checks recovery before and after
the atomic store marker. To reproduce a sanitizer finding
independently of compiler diagnostics, configure with
`-DMAPPED_FILE_IO_STRICT_WARNINGS=OFF`.

### Storage failure tests

The standard `commit_interruption` test kills a writer during `END_WRITE`
after growth, between two moves, and immediately before flushing. It checks
the interrupted original and the complete backup, then starts a fresh writer.

On Linux, `-DMAPPED_FILE_IO_TEST_FULL_DISK=ON` enables `full_disk`. It requires
Bubblewrap with permission to create a private mount. The test fills an isolated
8 MiB tmpfs during backup creation and during a growing insert.

### Opt-in Windows VHD tests

Run from an elevated x64 Visual Studio developer prompt with clang-cl, Ninja,
Python, PowerShell, and an NTFS temporary directory.

```bat
cmake -S . -B build-vhd -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release -DMAPPED_FILE_IO_TEST_VHD=ON
cmake --build build-vhd
ctest --test-dir build-vhd -L vhd -V --no-tests=error
```

Each test creates a disposable 64 MiB NTFS VHD. The in-page test detaches and
reattaches it while a read holds the old view, then checks that a retry reads
the original byte and the same process can write and read again.
`windows_full_disk` fills the volume and checks the original and backup after
failed backup creation and an oversized insert. The fixture removes the VHD
after each test.
