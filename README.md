# Mapped File I/O

A standalone C11 library for synchronous, path-based mapped file I/O. Reads
run a callback on the calling thread. Multiple readers can share the same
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

- Use `mapped_read()` to access a borrowed read view. If a mapping fault
  invalidates the read, discard its output and decide whether to retry.
- Call `mapped_write_begin()`, then `mapped_write()`, `mapped_insert()`, or
  `mapped_erase()`. Always call `mapped_write_end()` on the same thread after
  a successful begin, including after an edit error. Edits apply immediately,
  and ending the session flushes pending changes and releases the locks.
- Use `mapped_atomic_write()` for a separate atomic overwrite.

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

Each copy caches that address. The listener serves discovery only. Reads,
writes, and callbacks run on the calling thread and use the same mapping pool,
file locks, and thread-local write sessions. On POSIX, the owner installs the
SIGBUS handler on first protected use and shares one checkpoint registry.
Windows uses scoped structured exception handling for mapped I/O faults.

The owner's code remains loaded until process exit, even after the host
releases its plugin handle. Make the first API call outside loader callbacks.
In the child of a multithreaded POSIX process, call the library only after
`exec`.

## Verification

The suite includes simultaneous startup tests for two embedded copies and
for a mix of static and shared linking. It checks that both plugins share a
mapping, can use the same write session, recover after a mapping fault, and
continue working after plugin reload.

The dispatcher suite has passed on Linux, native Windows with MSVC, and
Android on a Supernote Nomad. The current macOS dispatcher code and plugin
test compiled for Apple Silicon and Intel. Native macOS runtime validation
of the dispatcher is pending. See the [implementation plan](plan.md) for
platform details and fault behavior.
