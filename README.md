# Mapped File I/O

A standalone C11 library for synchronous, path-based mapped file I/O. Read
scopes borrow bytes on the calling thread. Multiple readers can share the same
file, and a write session holds exclusive access until it ends.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

The default build produces a static library. Set `-DBUILD_SHARED_LIBS=ON`
when configuring to build a shared library. Include
[mapped_file_io.h](mapped_file_io.h) and link `c_mapped_file_io::c_mapped_file_io`.

## Read and write scopes

On POSIX, the read scope takes a trailing block. Compile strict-C callers with
`_POSIX_C_SOURCE=200809L` or equivalent POSIX declarations enabled before
including system headers so `<setjmp.h>` exposes the signal checkpoint API.

```c
mapped_status status;
MAPPED_READ_SCOPE(path, status) {
    inspect_bytes(mapped_data, mapped_size);
}
```

On Windows, put the block inside the macro call so MSVC can place its exception
handler after the body.

```c
MAPPED_READ_SCOPE(path, status, {
    inspect_bytes(mapped_data, mapped_size);
});
```

The block runs at most once. An empty file supplies `NULL` and zero. Keep the
borrowed pointer on the calling thread and inside the block. Discard read
outputs on any error. A mapping fault can bypass cleanup within the block.

```c
MAPPED_WRITE_SCOPE(path, status) {
    mapped_write(offset, bytes, size);
}
```

The write block also supports `mapped_insert()` and `mapped_erase()`. Edits
apply immediately. Ending the scope flushes pending changes and releases the
locks. The status reports a setup or cleanup failure or the first edit error.
Use `mapped_atomic_write()` for a separate atomic overwrite. The explicit
`mapped_write_begin()` and `mapped_write_end()` functions also support sessions
that span multiple calls.

Check `status` after the block. Place returns, jumps out of the block, and
other nonlocal exits after the scope so cleanup runs.

## Shared dispatcher

Plugins in the same process share one dispatcher, including when each plugin
statically embeds its own copy of `mapped_file_io.c`. A plugin linked to a shared
build can join the same dispatcher. Use copies built with the same dispatcher
interface.

On the first API call, a copy joins the existing dispatcher or claims its
endpoint and becomes the owner. Linux, Android, and macOS use a named local
socket. Windows uses a named pipe. The endpoint elects a single owner even
when plugins make their first calls at the same time. It gives each joining
copy the dispatcher's API address after checking that the peer belongs to the
same process.

Each copy caches that address. The listener serves discovery only. Reads and
writes run on the calling thread and use the same mapping pool,
file locks, and thread-local write sessions. On POSIX, the owner installs the
SIGBUS handler on first protected use and shares one checkpoint registry.
Windows uses scoped structured exception handling for mapped I/O faults.

The owner's code remains loaded until process exit, even after the host
releases its plugin handle. Make the first API call outside loader callbacks.
In the child of a multithreaded POSIX process, call the library only after
`exec`.

## Verification

The contract suite covers concurrent reads and writes, fault recovery, cache
eviction, write failures, and dispatcher reuse across executables and plugins.
It has run on Linux, native Windows with MSVC, and Android on a Supernote Nomad.

The [macOS tests workflow](https://github.com/Ziv-Ink/mapped-file-io/actions/workflows/macos.yml)
runs the CTest suite on Apple Silicon and Intel when changes are pushed to
`main`. Use **Run workflow** to start another run manually.
