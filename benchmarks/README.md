# Portable batch comparison

[Measured results by OS, CPU and filesystem](results/README.md) · [Summary CSV](results/summary.csv)

Run from the library repository. Use a new empty directory on the volume to
measure. The harness creates exclusive `trial-*` files, checks them and
removes them after each group. Pass an absolute path to a separate empty
directory instead of `.` to put backups on another volume.

```sh
work=$(mktemp -d)
python3 benchmarks/prepare.py . "$work"
cd "$work"
clang -std=gnu23 -O3 -flto -Wall -Wextra -Werror -pthread bench.c -o trial
./trial --self-test
./trial . > port-macos-26.6.1-apple-m5-apfs.csv
```

On Linux use GCC 15 and link with `-ldl` after `bench.c`. On Windows run
`windows.cmd` in the prepared directory with Visual Studio Build Tools,
LLVM and lld installed. It writes `timings.csv`. On Android compile with
the NDK arm64 API 30 Clang driver and `-ldl`. Run the executable from
`/data/local/tmp` with the current directory set to each empty test
directory in turn. On the Android 11 RK3566 system, `/data/local/tmp`
uses F2FS and `/sdcard` goes through FUSE.

Name each CSV `port-<system>.csv` using the OS version, CPU and storage
path, for example `port-android-11-rk3566-f2fs.csv` and
`port-android-11-rk3566-fuse.csv`. From the repository root run
`python3 benchmarks/analyze.py RESULTS_DIRECTORY`
with Python 3.9 or later. It accepts a subset of platforms, checks every
expected method, round, slot and timing interval in each file, and writes
`summary.csv` and `comparison.html`.

## Verification

Each 32-byte record starts with its three-byte index and a generation
byte. A deterministic pseudorandom sequence fills the remaining bytes.
Each write round changes the generation. The harness independently checks
the requested offsets and resets the result buffer before each read.
Run `--self-test` to check that a wrong record, a change that preserves
the byte sum, and a changed last byte all fail verification.

Keep these results separate from older runs that timed an additive checksum.
The read workload now measures copying the entire record. Shuffled access
visits the same dense prefix as sorted access.

## What the times include

Each group runs one untimed warm-up. Each method occupies every timing
slot equally often. Each has its own identically seeded file. The program
checks every byte of each requested record in submission order. It also
checks the length and contents of the entire source and any backup after
every write. These checks run outside the timer and warm the cache. The order
of workloads and platforms is fixed. Tiny times include timer overhead
and individual phases can be shorter than one clock tick. On macOS a
retained one-record read can finish within one tick, so each method runs
32 requests per timed round for that case. Every result has its own slot.
The CSV reports the average per request for that round.

- `open` includes opening and closing once per request. `keep` retains
  handles across requests. Retaining a handle lets mapped writes reuse a
  synchronized stage. Opening a new handle requires establishing a new
  stage on its first write even if the path exists.
- `growth` and `reserve` release capacity after execution. The latter
  reserves each request inside the timer. `reuse` grows on demand and
  retains capacity. `reserve_reuse` reserves in warm-up and retains capacity.
  These last two measure steady state after allocation.
- `stdio` uses a single buffered stream. `stdio_dual` applies each edit
  to a matching second file first. It lacks the library's recovery and
  locking guarantees. Both skip redundant seeks. For reads, both methods
  copy 32 bytes per record into preallocated result slots. The thread
  column gives the requested read participants. Writes use the internal
  copy policy.
- Small records are 32 bytes within the prefix of a 1 MiB file. Read
  groups have 10 rounds. Small writes have six. Overlapping writes use
  a 16-byte stride and revisit slots. A mixed record inserts four bytes
  and erases four from the original record. Stdio reads and transforms
  the affected prefix in memory. The large case overwrites 20 MiB once
  per request with four methods and four rounds.
- `submit_ns` includes timed reservations and adding jobs. `plan_ns`
  measures library preflight, including validation. A generated copy
  instruments preflight and explicit sync calls in the same translation
  unit. `flush_ns` includes explicit mapped view and file synchronization,
  directory sync where applicable and Windows timestamp updates. Stdio
  times `fflush` plus `fsync` or `_commit`. Implicit drains on seek or write
  remain in `other`, which is total minus measured flush for each sample.
  Phase medians can differ from the median total when added together.
- Ratios use the median of the paired baseline time divided by candidate
  time within the same round. A value above 1 favors the candidate.
  The win count records strict per-round wins. Small differences with
  few rounds should be treated as inconclusive.
