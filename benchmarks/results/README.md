# Mapped batches vs. standard file I/O

[Reads](#reads) · [Writes](#writes) · [Mixed edits by phase](#mixed-edits-by-phase) · [Android Note workload](#android-note-workload) · [Summary CSV](summary.csv) · [Raw portable samples](samples/)

**Above 1× means the mapped batch was faster.** Each number compares the same workload on the same machine. For example, 2× means the batch took half as long as stdio.

The largest gains came from shuffled reads. For 4,096 shuffled overwrites with an open handle, the mapped batch beat two stdio streams on every configuration. For mixed inserts and erases, stdio was faster. That test lets stdio transform one contiguous buffer before writing it back.

## Test systems

| OS | CPU | Memory | Storage path | Compiler |
|---|---|---:|---|---|
| macOS 26.6.1 | Apple M5, 10 cores | 24 GiB | APFS on SSD | Clang 22.1.8 |
| Linux Mint 22.2, kernel 6.8.0-155 | Intel Core i7-14700KF, 20 cores / 28 threads | 96 GiB | ext4 on Samsung 990 EVO Plus NVMe | GCC 15.2 |
| Linux Mint 22.2, kernel 6.8.0-155 | Intel Core i7-14700KF, 20 cores / 28 threads | 96 GiB | eCryptfs over the same ext4 volume | GCC 15.2 |
| Windows 11 Home 26H2, build 26300 | Intel Core i7-11370H, 4 cores / 8 threads | 16 GiB | NTFS on NVMe | clang-cl 22.1.8 |
| Android 11, API 30, kernel 4.19.193 | Rockchip RK3566, 4 Cortex-A55 cores up to 1.8 GHz | 3.75 GiB visible | F2FS on eMMC | NDK 30, Clang 21 |
| Android 11, API 30, kernel 4.19.193 | Rockchip RK3566, 4 Cortex-A55 cores up to 1.8 GHz | 3.75 GiB visible | FUSE over the same internal storage | NDK 30, Clang 21 |

On Android 11, F2FS is the direct path under `/data/local/tmp`. FUSE is the emulated storage path under `/sdcard`. Both use the same eMMC device.

All builds were 64-bit with optimization and LTO. The Android measurements used an ADB shell. The two Android rows measure different access paths on one device, as do the two Linux rows on one PC.

**Tested revision.** This run used a local build based on [1717605](https://github.com/Ziv-Ink/mapped-file-io/commit/1717605f967cc2fcf10da0e78e432d5bb3d3854f) with the access snapshot and edit planning changes. Those changes and the byte-verifying benchmark harness were unpublished at the time of this report. The [library hashes](source.txt) and [benchmark input hashes](inputs.sha256) identify exactly what was measured.

To filter the tables, download [the portable comparison](comparison.html) or [the Android Note comparison](android-11-rk3566/comparison.html) using **Download raw file** on GitHub. Open the saved HTML in a browser. Both work offline.

## How to read the tables

For each round we divide stdio time by mapped time, then take the median of those ratios. The portable tables use a pre-reserved reusable batch, one read participant and a retained file unless indicated. Stdio uses a buffered C stream and skips redundant seeks. The two-file baseline writes a second copy first. It lacks the library's locking and recovery guarantees. For the two-file tests, both files use the same storage path in the portable suite.

The [interactive comparison](comparison.html) also covers automatic growth, fresh reserve, unreserved reuse, up to four read participants and opening and closing for every request. Select **outside flush** to exclude explicit sync. The 20 MiB case uses growth and reserved reuse only.

## Reads

Each request copies 32 bytes per record. Shuffled reads visit a permutation of the same contiguous prefix. The stdio benchmark reads one record per call and seeks only when the next offset differs from the current position. The fixture is 1 MiB. All ratios use ten rounds.

### Sorted reads

| Target | 1 | 8 | 64 | 512 | 4,096 | 4,096 with 4 participants | 4,096 reopen |
|---|---:|---:|---:|---:|---:|---:|---:|
| macOS 26.6.1 · Apple M5 · APFS | 0.0057× | 0.0270× | 0.16× | 1.24× | 3.76× | 2.14× | 1.70× |
| Linux Mint 22.2 · i7-14700KF · ext4 | 0.0560× | 0.0891× | 0.32× | 1.35× | 2.18× | 1.73× | 1.63× |
| Linux Mint 22.2 · i7-14700KF · eCryptfs | 0.0469× | 0.0757× | 0.27× | 1.24× | 2.18× | 1.73× | 1.63× |
| Windows 11 26H2 · i7-11370H · NTFS | 0.0051× | 0.0065× | 0.0140× | 0.15× | 0.84× | 0.59× | 0.57× |
| Android 11 · RK3566 · F2FS | 0.18× | 0.22× | 0.41× | 1.51× | 2.72× | 2.19× | 1.71× |
| Android 11 · RK3566 · FUSE | 0.18× | 0.21× | 0.43× | 1.58× | 2.50× | 1.82× | 1.23× |

### Shuffled reads

| Target | 1 | 8 | 64 | 512 | 4,096 | 4,096 with 4 participants | 4,096 reopen |
|---|---:|---:|---:|---:|---:|---:|---:|
| macOS 26.6.1 · Apple M5 · APFS | 0.0057× | 0.0498× | 0.31× | 8.08× | 109.78× | 58.39× | 52.00× |
| Linux Mint 22.2 · i7-14700KF · ext4 | 0.0600× | 0.37× | 2.54× | 14.02× | 53.59× | 42.45× | 38.14× |
| Linux Mint 22.2 · i7-14700KF · eCryptfs | 0.0518× | 0.31× | 2.19× | 12.91× | 51.81× | 40.85× | 36.66× |
| Windows 11 26H2 · i7-11370H · NTFS | 0.0048× | 0.0247× | 1.01× | 7.64× | 46.85× | 33.25× | 26.42× |
| Android 11 · RK3566 · F2FS | 0.19× | 0.80× | 4.63× | 20.32× | 18.77× | 27.51× | 13.82× |
| Android 11 · RK3566 · FUSE | 0.17× | 0.76× | 4.52× | 19.64× | 17.30× | 25.63× | 8.42× |

## Writes

The small record cases use six rounds. Each mixed record inserts four bytes at the front and erases four original bytes at offset 16. The final case overwrites the whole 20 MiB file in one request over four rounds. Treat small differences as inconclusive.

### 4,096 records against a single stream, including flush

| Target | Sorted | Shuffled | Overlap | Mixed | 20 MiB |
|---|---:|---:|---:|---:|---:|
| macOS 26.6.1 · Apple M5 · APFS | 1.00× | 32.61× | 29.28× | 0.26× | 0.29× |
| Linux Mint 22.2 · i7-14700KF · ext4 | 0.34× | 0.96× | 0.94× | 0.32× | 0.53× |
| Linux Mint 22.2 · i7-14700KF · eCryptfs | 0.35× | 3.03× | 2.99× | 0.34× | 0.49× |
| Windows 11 26H2 · i7-11370H · NTFS | 0.37× | 4.34× | 3.59× | 0.29× | 0.47× |
| Android 11 · RK3566 · F2FS | 0.46× | 1.79× | 2.42× | 0.44× | 0.56× |
| Android 11 · RK3566 · FUSE | 0.55× | 1.50× | 1.64× | 0.41× | 0.80× |

### 4,096 records against a single stream, excluding flush

| Target | Sorted | Shuffled | Overlap | Mixed | 20 MiB |
|---|---:|---:|---:|---:|---:|
| macOS 26.6.1 · Apple M5 · APFS | 1.64× | 63.55× | 42.19× | 0.16× | 0.68× |
| Linux Mint 22.2 · i7-14700KF · ext4 | 0.70× | 23.02× | 15.61× | 0.24× | 0.74× |
| Linux Mint 22.2 · i7-14700KF · eCryptfs | 1.64× | 82.07× | 57.26× | 1.06× | 3.20× |
| Windows 11 26H2 · i7-11370H · NTFS | 0.27× | 11.42× | 9.16× | 0.0854× | 0.70× |
| Android 11 · RK3566 · F2FS | 1.08× | 7.32× | 8.11× | 0.31× | 0.52× |
| Android 11 · RK3566 · FUSE | 1.16× | 6.22× | 5.57× | 0.35× | 0.43× |

### 4,096 records against two streams, including flush

| Target | Sorted | Shuffled | Overlap | Mixed | 20 MiB |
|---|---:|---:|---:|---:|---:|
| macOS 26.6.1 · Apple M5 · APFS | 1.97× | 66.47× | 60.01× | 0.53× | 0.59× |
| Linux Mint 22.2 · i7-14700KF · ext4 | 0.68× | 1.95× | 1.87× | 0.68× | 1.17× |
| Linux Mint 22.2 · i7-14700KF · eCryptfs | 0.70× | 6.03× | 6.10× | 0.69× | 0.94× |
| Windows 11 26H2 · i7-11370H · NTFS | 0.68× | 8.66× | 7.51× | 0.56× | 0.96× |
| Android 11 · RK3566 · F2FS | 1.05× | 3.70× | 4.76× | 0.83× | 1.12× |
| Android 11 · RK3566 · FUSE | 1.16× | 2.99× | 3.37× | 0.90× | 1.22× |

### 4,096 records against two streams, excluding flush

| Target | Sorted | Shuffled | Overlap | Mixed | 20 MiB |
|---|---:|---:|---:|---:|---:|
| macOS 26.6.1 · Apple M5 · APFS | 3.28× | 132.62× | 86.58× | 0.31× | 1.35× |
| Linux Mint 22.2 · i7-14700KF · ext4 | 1.46× | 46.67× | 30.87× | 0.49× | 1.41× |
| Linux Mint 22.2 · i7-14700KF · eCryptfs | 3.26× | 164.02× | 115.59× | 2.11× | 6.26× |
| Windows 11 26H2 · i7-11370H · NTFS | 0.58× | 22.63× | 19.07× | 0.16× | 1.45× |
| Android 11 · RK3566 · F2FS | 2.13× | 14.98× | 15.94× | 0.62× | 1.74× |
| Android 11 · RK3566 · FUSE | 2.26× | 13.01× | 10.99× | 0.62× | 1.55× |

### 4,096 records with reopen against a single stream, including flush

| Target | Sorted | Shuffled | Overlap | Mixed | 20 MiB |
|---|---:|---:|---:|---:|---:|
| macOS 26.6.1 · Apple M5 · APFS | 0.17× | 4.94× | 5.74× | 0.0585× | 0.0778× |
| Linux Mint 22.2 · i7-14700KF · ext4 | 0.24× | 0.69× | 0.67× | 0.24× | 0.33× |
| Linux Mint 22.2 · i7-14700KF · eCryptfs | 0.21× | 1.78× | 1.77× | 0.20× | 0.31× |
| Windows 11 26H2 · i7-11370H · NTFS | 0.21× | 2.12× | 1.79× | 0.18× | 0.39× |
| Android 11 · RK3566 · F2FS | 0.16× | 0.60× | 0.54× | 0.15× | 0.57× |
| Android 11 · RK3566 · FUSE | 0.0702× | 0.23× | 0.23× | 0.0755× | 0.40× |

### 64 records against a single stream, including flush

| Target | Sorted | Shuffled | Overlap | Mixed |
|---|---:|---:|---:|---:|
| macOS 26.6.1 · Apple M5 · APFS | 0.37× | 1.75× | 1.80× | 0.36× |
| Linux Mint 22.2 · i7-14700KF · ext4 | 0.34× | 0.34× | 0.35× | 0.33× |
| Linux Mint 22.2 · i7-14700KF · eCryptfs | 0.33× | 0.38× | 0.39× | 0.34× |
| Windows 11 26H2 · i7-11370H · NTFS | 0.27× | 0.38× | 0.34× | 0.28× |
| Android 11 · RK3566 · F2FS | 0.41× | 0.54× | 0.50× | 0.40× |
| Android 11 · RK3566 · FUSE | 0.45× | 0.49× | 0.52× | 0.44× |

## Mixed edits by phase

Times in ms for 4,096 inserts and 4,096 erases. Submit and planning are included in mapped work outside flush. Phase medians are independent and may not add up to total time.

| Target and method | Submit | Plan | Outside flush | Flush | Total |
|---|---:|---:|---:|---:|---:|
| macOS 26.6.1 · Apple M5 · APFS single | — | — | 0.013 | 0.027 | 0.040 |
| macOS 26.6.1 · Apple M5 · APFS dual | — | — | 0.025 | 0.054 | 0.079 |
| macOS 26.6.1 · Apple M5 · APFS mapped | 0.015 | 0.012 | 0.081 | 0.073 | 0.153 |
| Linux Mint 22.2 · i7-14700KF · ext4 single | — | — | 0.022 | 1.327 | 1.352 |
| Linux Mint 22.2 · i7-14700KF · ext4 dual | — | — | 0.045 | 2.775 | 2.823 |
| Linux Mint 22.2 · i7-14700KF · ext4 mapped | 0.014 | 0.015 | 0.090 | 4.108 | 4.197 |
| Linux Mint 22.2 · i7-14700KF · eCryptfs single | — | — | 0.101 | 1.360 | 1.465 |
| Linux Mint 22.2 · i7-14700KF · eCryptfs dual | — | — | 0.210 | 2.798 | 3.007 |
| Linux Mint 22.2 · i7-14700KF · eCryptfs mapped | 0.014 | 0.019 | 0.100 | 4.241 | 4.334 |
| Windows 11 26H2 · i7-11370H · NTFS single | — | — | 0.064 | 0.595 | 0.662 |
| Windows 11 26H2 · i7-11370H · NTFS dual | — | — | 0.118 | 1.095 | 1.226 |
| Windows 11 26H2 · i7-11370H · NTFS mapped | 0.036 | 0.039 | 0.736 | 1.535 | 2.265 |
| Android 11 · RK3566 · F2FS single | — | — | 0.812 | 4.909 | 5.723 |
| Android 11 · RK3566 · F2FS dual | — | — | 1.630 | 8.018 | 9.651 |
| Android 11 · RK3566 · F2FS mapped | 0.320 | 0.440 | 2.581 | 8.855 | 11.441 |
| Android 11 · RK3566 · FUSE single | — | — | 0.833 | 5.275 | 6.109 |
| Android 11 · RK3566 · FUSE dual | — | — | 1.479 | 11.711 | 13.248 |
| Android 11 · RK3566 · FUSE mapped | 0.284 | 0.376 | 2.289 | 12.327 | 14.730 |

## Verification and scope

The full portable set has 13,248 measured samples across six configurations. Each passed the harness checks and the offline audit of timing intervals, methods, rounds and balanced slot counts. Setup and verification are outside the timer. Every read record and every resulting source and backup were checked for contents. File sizes were also checked after writes. The warm-up and verification keep the data warm. The one-record retained macOS 26.6.1 cases average 32 reads per measured sample to account for timer resolution.

The timing includes explicit mapped view and descriptor sync calls, directory sync where applicable and Windows timestamp updates. Stdio flush time includes fflush and fsync or _commit. Implicit drains caused by seeking or writing stay in the time outside flush. The OS and device determine the behavior of these calls. Compare methods within each target.

Raw [portable samples](samples/) use nanoseconds. The [summary](summary.csv) uses microseconds. Each configuration has 2,208 timed samples. The larger file write uses four rounds, so small differences may not repeat.

## Android Note workload

**Android 11 · Rockchip RK3566 · F2FS and FUSE**. The source and backup columns identify the path used for each file.

[Interactive Note comparison](android-11-rk3566/comparison.html) · [Read results](android-11-rk3566/read-pairs.csv) · [Write results with flush breakdown](android-11-rk3566/write-pairs.csv) · [Eviction checks](android-11-rk3566/cold-summary.csv) · [Packed control](android-11-rk3566/packed-summary.csv)

[All read timings](android-11-rk3566/read-summary.csv) · [All write timings](android-11-rk3566/write-summary.csv)

The companion suite measures the file operations used by the Note app. It excludes UI and rendering. A copy of a 1,021,513-byte note was used for reads only. All write fixtures were synthetic. This suite uses its own parser and checksum checks for reads. It checks whole files before and after writes.

### Warm reads from the note copy

Times in µs for an open handle. The mapped column uses a single participant. The last column requests up to four participants for independent jobs. Each comparison includes 12 rounds.

| Storage | Read | Jobs | Stdio | Mapped | 1 participant | Up to 4 |
|---|---:|---:|---:|---:|---:|---:|
| F2FS | footer index | 1 | 7.82 | 31.913 | 0.24× | — |
| F2FS | page chain | 1 | 268.917 | 187.924 | 1.43× | — |
| F2FS | pages sequential | 2 | 235.138 | 166.123 | 1.39× | 1.37× |
| F2FS | pages scattered | 2 | 234.318 | 168.839 | 1.37× | 1.44× |
| F2FS | blocks 128k | 4 | 616.972 | 369.736 | 1.71× | 2.06× |
| F2FS | blocks 1m | 4 | 1294.271 | 667.406 | 1.94× | 2.70× |
| F2FS | full scan | 4 | 1283.115 | 654.355 | 1.96× | 2.59× |
| F2FS | tiny | 1 | 3.378 | 30.51 | 0.11× | — |
| F2FS | tiny | 8 | 27.818 | 31.427 | 0.88× | 0.34× |
| F2FS | tiny | 32 | 119.128 | 36.294 | 3.21× | 1.33× |
| FUSE | footer index | 1 | 10.53 | 40.785 | 0.24× | — |
| FUSE | page chain | 1 | 281.203 | 202.672 | 1.39× | — |
| FUSE | pages sequential | 2 | 245.401 | 177.68 | 1.37× | 1.65× |
| FUSE | pages scattered | 2 | 241.682 | 178.281 | 1.36× | 1.64× |
| FUSE | blocks 128k | 4 | 608.709 | 358.458 | 1.72× | 2.31× |
| FUSE | blocks 1m | 4 | 1270.208 | 671.49 | 1.89× | 2.64× |
| FUSE | full scan | 4 | 1259.708 | 670.907 | 1.87× | 2.60× |
| FUSE | tiny | 1 | 5.438 | 56.802 | 0.10× | — |
| FUSE | tiny | 8 | 32.794 | 41.727 | 0.80× | 0.35× |
| FUSE | tiny | 32 | 121.661 | 37.376 | 3.21× | 1.44× |

### Note saves compared with the app-style stdio mirror

The app-style baseline saves the source and then mirrors the changed tail starting at the old backup index. It also synchronizes the directories. Mapped writes stage the edits in the backup before publishing to the source. The two approaches perform different durability work. Each mapped request uses a fresh edit batch. Multiple edits reserve space inside the timer.

Times in ms. The columns through **Ratio** use retained handles. **Reopen** compares opening and closing on each request. Six rounds were measured at 1 MiB and three at 8 MiB.

With the handle kept open, mapped writes finished faster in 15 of 16 comparisons. When reopening for every save, stdio won all 16.

| Source | Backup | MiB | Tail | Stdio total | Mapped total | Stdio flush | Mapped flush | Outside flush ratio | Ratio | Reopen |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| F2FS | F2FS | 1 | shrink | 7.370 | 3.976 | 7.070 | 3.468 | 0.62× | 1.78× | 0.29× |
| F2FS | F2FS | 1 | growth | 15.816 | 7.567 | 14.714 | 6.243 | 0.84× | 2.14× | 0.49× |
| F2FS | F2FS | 8 | shrink | 7.623 | 3.608 | 7.325 | 3.129 | 0.65× | 2.19× | 0.06× |
| F2FS | F2FS | 8 | growth | 75.137 | 64.240 | 59.436 | 48.670 | 0.98× | 1.17× | 0.36× |
| F2FS | FUSE | 1 | shrink | 10.821 | 5.815 | 8.800 | 3.984 | 1.03× | 1.74× | 0.15× |
| F2FS | FUSE | 1 | growth | 17.452 | 9.436 | 15.982 | 6.309 | 0.56× | 1.92× | 0.24× |
| F2FS | FUSE | 8 | shrink | 13.233 | 7.871 | 9.190 | 3.918 | 1.02× | 1.68× | 0.07× |
| F2FS | FUSE | 8 | growth | 77.053 | 75.313 | 63.597 | 55.897 | 0.69× | 1.02× | 0.33× |
| FUSE | F2FS | 1 | shrink | 10.932 | 6.480 | 8.742 | 4.942 | 1.44× | 1.67× | 0.40× |
| FUSE | F2FS | 1 | growth | 18.613 | 10.564 | 16.813 | 6.754 | 0.54× | 1.82× | 0.50× |
| FUSE | F2FS | 8 | shrink | 11.993 | 8.091 | 7.812 | 4.535 | 1.19× | 1.46× | 0.10× |
| FUSE | F2FS | 8 | growth | 83.369 | 77.416 | 66.697 | 57.575 | 0.75× | 1.05× | 0.39× |
| FUSE | FUSE | 1 | shrink | 13.773 | 9.603 | 9.361 | 6.361 | 1.30× | 1.45× | 0.18× |
| FUSE | FUSE | 1 | growth | 21.334 | 13.887 | 18.797 | 8.083 | 0.54× | 1.74× | 0.26× |
| FUSE | FUSE | 8 | shrink | 15.723 | 11.941 | 8.004 | 4.990 | 1.10× | 1.27× | 0.10× |
| FUSE | FUSE | 8 | growth | 82.385 | 83.177 | 70.819 | 60.583 | 0.51× | 1.00× | 0.34× |

### Individual edits and batches

1 MiB synthetic fixture with source and backup on the same storage and handles kept open. Times in ms. The last two columns compare end-to-end time against one buffered stream and two independently updated streams. Separate tests include a volatile staging control, called mapped_ram. It provides no persistent backup and is excluded from these production comparisons.

| Storage | Edit | Single | Dual | Mapped | Mapped flush | vs single | vs dual |
|---|---:|---:|---:|---:|---:|---:|---:|
| F2FS | word 8 | 1.398 | 2.440 | 3.484 | 3.203 | 0.39× | 0.71× |
| F2FS | overwrite 16k | 1.867 | 3.334 | 4.188 | 3.865 | 0.44× | 0.81× |
| F2FS | append 64k | 4.103 | 5.293 | 8.017 | 7.065 | 0.48× | 0.69× |
| F2FS | shrink 128k | 1.202 | 2.044 | 2.338 | 1.757 | 0.51× | 0.85× |
| F2FS | note tail shrink | 1.630 | 2.787 | 3.976 | 3.468 | 0.42× | 0.71× |
| F2FS | note tail growth | 3.057 | 8.755 | 7.567 | 6.243 | 0.42× | 1.10× |
| F2FS | mixed edit | 17.915 | 35.838 | 31.214 | 25.528 | 0.57× | 1.15× |
| F2FS | insert middle | 13.024 | 25.722 | 23.794 | 19.891 | 0.54× | 1.08× |
| F2FS | erase middle | 12.438 | 26.367 | 23.400 | 19.952 | 0.53× | 1.16× |
| F2FS | adjacent32 | 1.674 | 3.153 | 3.558 | 3.197 | 0.45× | 0.86× |
| F2FS | sorted1024 | 2.652 | 5.505 | 5.629 | 4.988 | 0.41× | 1.09× |
| F2FS | shuffled4096 | 18.192 | 34.781 | 10.889 | 8.135 | 1.66× | 3.20× |
| F2FS | spread256 | 22.575 | 42.574 | 34.975 | 32.535 | 0.65× | 1.16× |
| F2FS | inserts32 | 22.019 | 44.241 | 37.007 | 31.566 | 0.62× | 1.21× |
| F2FS | erases32 | 21.636 | 41.998 | 37.192 | 31.187 | 0.57× | 1.11× |
| FUSE | word 8 | 2.429 | 4.751 | 5.534 | 5.100 | 0.45× | 0.86× |
| FUSE | overwrite 16k | 3.051 | 6.258 | 8.249 | 7.616 | 0.39× | 0.76× |
| FUSE | append 64k | 5.150 | 9.524 | 12.830 | 7.798 | 0.41× | 0.83× |
| FUSE | shrink 128k | 2.816 | 5.907 | 6.655 | 2.745 | 0.42× | 0.85× |
| FUSE | note tail shrink | 3.608 | 6.957 | 9.603 | 6.361 | 0.38× | 0.74× |
| FUSE | note tail growth | 5.571 | 9.078 | 13.887 | 8.083 | 0.41× | 0.65× |
| FUSE | mixed edit | 20.450 | 49.432 | 49.041 | 34.595 | 0.43× | 1.00× |
| FUSE | insert middle | 21.146 | 35.540 | 41.318 | 28.261 | 0.48× | 0.89× |
| FUSE | erase middle | 55.627 | 94.745 | 45.405 | 33.654 | 1.28× | 2.32× |
| FUSE | adjacent32 | 3.510 | 6.573 | 7.733 | 7.133 | 0.44× | 0.83× |
| FUSE | sorted1024 | 5.266 | 8.965 | 12.355 | 10.678 | 0.42× | 0.79× |
| FUSE | shuffled4096 | 18.666 | 32.152 | 14.802 | 10.844 | 1.40× | 2.32× |
| FUSE | spread256 | 28.062 | 51.198 | 50.901 | 47.868 | 0.53× | 1.01× |
| FUSE | inserts32 | 25.456 | 52.231 | 49.231 | 36.644 | 0.56× | 1.03× |
| FUSE | erases32 | 92.697 | 176.999 | 57.304 | 45.484 | 1.46× | 2.93× |

### What changes when stdio can pack writes?

This control knows every 32-byte record in a contiguous 128 KiB region is overwritten exactly once. It packs the shuffled input into a buffer and uses one write per file. Packing and allocation are timed. The mapped side submits a fresh reserved batch. All handles stay open. The packed result depends on knowing the final coverage of the whole region.

The original control reports total time. A [second 12-round run](android-11-rk3566/packed-phases.csv) used the Note benchmark's sync wrappers to time each phase in ms. The outputs, method order and round numbers were checked against the original control.

| Storage | Method | Outside flush | Flush | Total |
|---|---|---:|---:|---:|
| F2FS | Two stdio streams, one write per edit per file | 27.783 | 7.529 | 35.197 |
| F2FS | Two stdio streams, packed | 0.761 | 7.290 | 8.088 |
| F2FS | Mapped with backup | 2.077 | 8.153 | 10.159 |
| FUSE | Two stdio streams, one write per edit per file | 20.550 | 9.965 | 30.926 |
| FUSE | Two stdio streams, packed | 0.692 | 9.567 | 10.224 |
| FUSE | Mapped with backup | 2.035 | 9.899 | 11.947 |

### Coverage

The Android audit checked 5,664 read timings, 4,656 write timings, 120 original packed controls and 240 cache eviction trials. The additional 120 packed timings bring the combined count including portable runs to 24,048. Cache eviction sometimes left resident pages. The cold summary counts only matched pairs with zero observed resident pages before both reads. A blank timing means no eligible pair.

The 8 MiB growth test with both files accessed through FUSE had a 0.9951× paired ratio. At three rounds this is effectively tied.
