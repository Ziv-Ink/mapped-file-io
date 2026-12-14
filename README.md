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
    uint8_t value;
    MAPPED_FILE_READ(path, bytes, size, 1, status) {
        value = size ? bytes[0] : 0;
    } ON_ERROR {
        value = 0;
    }
    if (status == MAPPED_FILE_OK) *out = value;
    return status;
}

mapped_file_status replace_first_byte(const char *path, uint8_t value)
{
    mapped_file_status status;
    MAPPED_FILE_WRITE(path, status) {
        mapped_file_overwrite(0, &value, 1);
    }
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

Queue overwrites, inserts, and erases using offsets in the original file.
The scope copies payloads when queued. Inserts at one offset keep their call
order, erases remove original bytes, and the last overwrite of a surviving
byte wins. On normal exit the writer applies the batch, resizing at most
once. A top-level `break` or `continue` also commits. Check `status` after
the scope. Recording or planning errors discard all edits. A failure after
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
entry to fail. An interruption during copying may leave an incomplete backup.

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

### Opt-in Windows in-page regression

Run from an elevated x64 Visual Studio developer prompt with clang-cl, Ninja,
Python, PowerShell, and an NTFS temporary directory.

```bat
cmake -S . -B build-vhd -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release -DMAPPED_FILE_IO_TEST_VHD=ON
cmake --build build-vhd
ctest --test-dir build-vhd -L vhd -V --no-tests=error
```

The test creates a disposable 64 MiB VHD, detaches and reattaches it while a
read holds the old view, and observes a native in-page error at the accessed
address. It checks that one retry reads the original byte and the same process
can write and read the file again. The fixture removes the VHD after the run.
