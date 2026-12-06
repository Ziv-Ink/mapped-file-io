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

Include [mapped_file_io.h](mapped_file_io.h) and link
`c_mapped_file_io::c_mapped_file_io`.

- Use `mapped_read()` to access a borrowed read view. If a mapping fault
  invalidates the read, discard its output and decide whether to retry.
- Call `mapped_write_begin()`, then `mapped_write()`, `mapped_insert()`, or
  `mapped_erase()`. Always call `mapped_write_end()` on the same thread after
  a successful begin, including after an edit error. Edits apply immediately,
  and ending the session flushes pending changes and releases the locks.
- Use `mapped_atomic_write()` for a separate atomic overwrite.

The standalone suite has been verified on Linux, Windows with MSVC, and
Android on a Supernote Nomad. Native macOS verification is pending. See the
[implementation plan](plan.md) for platform details and fault behavior.

The original C++ library is available on the [legacy-cpp branch](https://github.com/Ziv-Ink/mapped-file-io/tree/legacy-cpp).
