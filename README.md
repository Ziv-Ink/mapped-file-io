# Mapped File I/O

A C23 library for synchronous, path-based file access on Windows and POSIX.
Include `mapped_file_io.h` and link the CMake target `mapped_file_io`. The
process-wide pool shares mappings by file identity across participating plugins.
Each file permits multiple readers or one writer. A queued writer has priority
over new readers. Scopes cannot nest on the same thread.

## Read and edit

```c
#include "mapped_file_io.h"

mapped_file_status first_byte(const char *path, uint8_t *out)
{
    uint8_t value = 0;
    MAPPED_FILE_READ(path, status, 1) {
        value = size ? data[0] : 0;
    } MAPPED_FILE_END();
    if (status == MAPPED_FILE_OK) *out = value;
    return status;
}

mapped_file_status replace_first_byte(const char *path, uint8_t value)
{
    MAPPED_FILE_WRITE(path, status) {
        mapped_file_overwrite(0, &value, 1);
    } MAPPED_FILE_END();
    return status;
}
```

A read lends `data` and `size` for the duration of the block. Check the final
status before using its output. A write exposes `mapped_file_overwrite`,
`mapped_file_insert`, and `mapped_file_erase` and flushes edits at scope exit.
The optional third argument is the number of retries after a mapping fault.
It defaults to zero. A retry reacquires the path and restarts the block.
A write stops replaying once an edit may have changed the file.

Use `mapped_file_atomic_overwrite` outside a scope for a patch that fits in
one naturally aligned 4- or 8-byte word. `MAPPED_FILE_WRITE_UNCONFIRMED`
means the store may have happened and the save could not be confirmed.
See [the public header](mapped_file_io.h) for status codes, early returns,
borrowed-pointer lifetimes, and signal requirements.

## Build and test

Use a C23 compiler. On Windows use clang-cl with the Windows SDK and the
MSVC build environment. CMake propagates the exception-handling options to
callers. On POSIX the scope macros require compiler cleanup attributes and
POSIX signal declarations.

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
