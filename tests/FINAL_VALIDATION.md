# Pre-publication validation

The library and public header used by the desktop matrix and portable
benchmark have the following SHA-256 digests.

| File | SHA-256 |
| --- | --- |
| mapped_file_io.c | `04031f7a9e42f837d51cfe03b5d5c11c69a49b6b23f7dc3830d5060597533030` |
| mapped_file_io.h | `5116d9218e61d2c7fd2ce336fb914204887eacf151267954b5ad18ee07764c00` |

## Desktop runs

[Per-profile counts](desktop-tests.csv) include repeated runs of the same
tests under different compilers and instrumentation. All 1,401 CTest
executions passed. The standalone checkout also passed 58
tests on native Apple silicon and 58 under x86-64 Rosetta translation.
These two runs bring the total to 1,517. Rosetta exposed 4 KiB process
pages on a 16 KiB kernel. Four initial tests used a truncated offset that
could still be read on that kernel. The updated fixtures cross the kernel
page boundary and keep their original fault and recovery assertions.
The translated run does not establish native Intel hardware behavior. The caller examples compiled together and
a scratch file passed the read, append and reopen check.

| Host | Compilers | Checks | Passed |
| --- | --- | --- | ---: |
| macOS arm64 | Apple Clang 21, LLVM 22.1.8, GCC 16.1 | Strict Release and ASan + UBSan on all three, TSan on both Clangs, OpenMP on LLVM and GCC, coverage | 526 |
| Linux x86-64 | GCC 14.3 and 15.2, Clang 18.1.3 | Strict Release, ASan + UBSan and TSan on all three, Clang LSan and MSan, GCC OpenMP, GCC 15 full disk, coverage | 701 |
| Windows x64 | clang-cl 22.1.8, MSVC 19.44 | Strict and ASan on both, clang-cl UBSan, paging faults and full disk on a private virtual disk with both compilers | 174 |

The tests cover callbacks and argument packing, reserve and reuse, read-only
handles, dynamic workers, mixed and overlapping edits, file identity changes,
backup conflicts, recovery, real mapped faults and interrupted commits.
Coverage includes the copies of the implementation linked into test modules.
Clang static analysis completed without diagnostics on macOS and Linux.

| Implementation coverage | Functions | Lines | Branches |
| --- | ---: | ---: | ---: |
| macOS | 154/155 | 96.94% | 78.86% |
| Linux | 154/155 | 96.89% | 78.79% |

The review made the planner's allocation check explicit for retained and
temporary storage. Linux Clang consumers receive the link flag required by
the optimized archive. The GCC TSan build applies its existing
`_FORTIFY_SOURCE` exception to the optimized test translation unit because
it includes the library and jumps out of real fault handlers. The Windows
metadata test now checks that a timestamp change after the last confirmed
write preserves the older backup.
The public API is unchanged by these fixes.

## Reproducing the checks

Run the commands from the directory containing `mapped_file_io.c`.
Choose a new build directory for each compiler and sanitizer.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang
cmake --build build --parallel
ctest --test-dir build --output-on-failure --no-tests=error
sh tests/coverage.sh build-coverage
```

- Select `MAPPED_FILE_IO_SANITIZER` with `-D` at configure time. Common
  POSIX values are `address,undefined` and `thread`. Use separate `memory`
  and `leak` builds with Clang on Linux. Set `MAPPED_FILE_IO_TEST_OPENMP=ON`
  with an OpenMP compiler and runtime in the strict and ASan builds.
- On Linux, `MAPPED_FILE_IO_TEST_FULL_DISK=ON` exercises ENOSPC on a
  disposable tmpfs. On Windows, `MAPPED_FILE_IO_TEST_VHD=ON` needs an
  elevated process with virtual disk support. Keep these tests on their
  isolated volumes.
- On Windows use an x64 Visual Studio developer shell, Ninja and
  `-DCMAKE_C_COMPILER=clang-cl` or `-DCMAKE_C_COMPILER=cl`. For clang-cl
  use separate `address` and `undefined` builds. For native MSVC ASan use
  RelWithDebInfo, `-DCMAKE_C_FLAGS=/fsanitize=address`,
  `-DCMAKE_EXE_LINKER_FLAGS=/INCREMENTAL:NO` and
  `-DCMAKE_SHARED_LINKER_FLAGS=/INCREMENTAL:NO`.

## Android arm64

[Nomad test output](nomad-results.txt) records the pass lines and the
separate runtime control. On the Nomad running Android 11, the regular
and ASan + UBSan profiles passed on both private and shared storage.
Each profile and storage combination exercised 5,248 generated edits,
one to 130 read participants, mapped truncation, retries, worker faults,
OpenMP and two independently linked copies. Private storage also
exercised file permissions, symlink identity and repeated loading. Both
JNI variants linked and all eight invalid callback cases failed compilation
as expected. The tests ran through ADB without installing a plugin.

Both volumes passed the recovery checks for each build, including all
40 combinations of ten interrupted commit phases, two volumes and two
profiles. The Android linker warned about an ignored processor-specific
entry in the NDK sanitizer runtime. The standalone stock TSan control
printed `start` and segfaulted before its child printed anything. It
links no library code. Android TSan remains unverified. Desktop TSan
passed on macOS and Linux.

The library also compiled for iOS arm64. No iOS runtime test was run.
For hosted runs, see [Library tests](https://github.com/Ziv-Ink/mapped-file-io/actions/workflows/macos.yml).

With NDK 30.0.14904198, set `CC` to the absolute path of
`aarch64-linux-android30-clang` and select the device with `ANDROID_SERIAL`.
Only the compiled fixtures and test script need to go to the device.

```sh
sh tests/nomad/build.sh "$CC" build-nomad
private=$(adb shell mktemp -d /data/local/tmp/mfio-reg.XXXXXXXX)
shared=$(adb shell mktemp -d /sdcard/mfio-reg.XXXXXXXX)
adb push build-nomad/regular build-nomad/asan build-nomad/run.sh "$private/"
adb shell "sh $private/run.sh $private $shared"
python3 tests/nomad/interruption.py "$ANDROID_SERIAL" "$private" "$private"
python3 tests/nomad/interruption.py "$ANDROID_SERIAL" "$private" "$shared"
```

The interruption tests terminate a paused test writer, verify exact bytes
and check that a subsequent writer can acquire the lock. They do not
simulate power loss. Remove only the two scratch directories created for
the run when finished.
