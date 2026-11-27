# Running the contract tests

Configure the module with `MAPPED_FILE_IO_BUILD_TESTS=ON`, build it, then run `ctest --test-dir build -C Release --output-on-failure --no-tests=error`. CTest uses a new fixture directory per invocation and retains its contents on failure. Run a second build with `MAPPED_FILE_IO_DISABLE_ATOMICS=ON` to exercise that configuration.

Public API and portable edit-oracle tests compile independently and link the same static archive as an application. The three-source consumer creates a lambda in one translation unit, executes it in another and compares the returned error in a third. Additional standalone test executables link privately instrumented archives to trigger failures during mapping, flushing, publication, worker launch and atomic stores. A few internal fixtures inspect state such as worker ownership and arena allocation inside a test-only build of the backend. Production targets omit those hooks.

Linux and Android additionally link real executable and shared-object participants. Loader tests run in fresh processes to exercise first use, concurrent election, nested calls, incompatible layouts, image pinning and borrowed descriptor locks across plugin boundaries. Native signal/SEH fixtures intentionally trigger paging failures and use bounded processes. Run those cases with native signal handling. Use the ordinary public and failure-accounting tests for ASan/UBSan instrumentation.

## Android

Use the NDK toolchain and a 64-bit target. The following uses variables supplied by the caller. Set `private_data` and `backup_root` to device directories that permit durable pathname publication, `shared_data` to the second storage provider and `exec_root` to a directory that permits native executable loading.

```sh
cmake -S . -B build-android -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release
cmake --build build-android --parallel
python3 tests/run_android.py build-android --serial "$device" --exec-root "$exec_root" \
  --backup-root "$backup_root" --data-root "$private_data" --data-root "$shared_data"
```

The runner uses unique disposable directories on the supplied roots, verifies exit status, applies timeouts and reports skips separately. It exercises pathname backups into the selected backup filesystem, descriptors on both data filesystems and cross-storage descriptor backups in both directions. Some devices deny hard links to the shell user. The forced fallback test probes the native link operation in the same directory and verifies that the backend preserves the original and any competing destination when the kernel refuses publication.
