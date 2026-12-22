#!/bin/sh
# Give the full path of an API 30 arm64
# NDK Clang driver and a fresh output directory.
set -eu
cc=${1:?NDK compiler}
r=${2:?output directory}
rt=$("$cc" --print-resource-dir)/lib/linux
mkdir "$r"
r=$(cd "$r" && pwd)
cd "$(dirname "$0")/../.."
opts="-std=gnu23 -O2 -Werror -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wformat=2 -Wundef -Wcast-qual -Wcast-align -Wnull-dereference -Wswitch-enum -Wfloat-equal -Wvla -Wdouble-promotion -Wstrict-prototypes -Wthread-safety -Wconditional-uninitialized -Wextra-semi -I."
for profile in regular asan;do
    out=$r/$profile
    mkdir -p "$out"
    flags=""
    if test "$profile" = asan; then
        flags="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
        cp "$rt"/libclang_rt.asan-aarch64-android.so "$rt"/libclang_rt.ubsan_standalone-aarch64-android.so "$out/"
    fi
    for t in batch mixed_edits signatures posix;do
        extra=""
        if test "$t" = signatures; then extra=-DBAD_CASE=0; fi
        "$cc" $opts $flags $extra ./mapped_file_io.c "./tests/$t.c" -ldl -o "$out/$t"
    done
    "$cc" $opts $flags -DMAPPED_FILE_TEST_HOOKS ./tests/failures.c -ldl -o "$out/failures"
    "$cc" $opts $flags ./tests/snapshot.c -ldl -o "$out/snapshot"
    "$cc" $opts $flags ./tests/optimized.c -ldl -o "$out/optimized"
    "$cc" $opts $flags ./tests/resources.c -ldl -o "$out/resources"
    "$cc" $opts $flags ./tests/guard_failures.c -ldl -o "$out/guard_test"
    "$cc" $opts $flags -DMAPPED_FILE_TEST_HOOKS -fopenmp -static-openmp ./mapped_file_io.c ./tests/posix.c -ldl -o "$out/omp"
    "$cc" $opts $flags ./tests/peer_host.c -ldl -o "$out/peer_host"
    "$cc" $opts $flags ./tests/generations.c -ldl -o "$out/generations"
    "$cc" $opts $flags -fvisibility=hidden -shared -fPIC -DMFIO_GENERATION -Wl,-soname,plugin.so ./tests/generations.c ./mapped_file_io.c -ldl -o "$out/libgeneration.so"
    for side in a b; do
        "$cc" $opts $flags -fvisibility=hidden -shared -fPIC -DMAPPED_FILE_TEST_HOOKS ./tests/peer_faults.c ./mapped_file_io.c -ldl -o "$out/libpeer_$side.so"
        "$cc" $opts $flags -fvisibility=hidden -shared -fPIC -DMFIO_EMBED_TEST ./tests/copies.c ./mapped_file_io.c -ldl -o "$out/libcopy_$side.so"
    done
    "$cc" $opts $flags ./tests/copies.c -ldl -o "$out/copy_host"
    echo "$profile compiled"
done
# Check both JNI fixture variants without packaging or installing them.
for side in A B; do
    "$cc" $opts -shared -fPIC -fvisibility=hidden -DMAPPED_FILE_TEST_HOOKS -DMFIO_JNI \
        "-DSIDE=\"$side\"" "-DFUNCTION=Java_fixture_Mfio_run$side" \
        ./mapped_file_io.c ./tests/peer_faults.c ./tests/nomad/jni.c \
        -Wl,--no-undefined -ldl -llog -o "$r/jni_$side.so"
done
for n in 1 2 3 4 5 6 7 8; do
    if "$cc" $opts -DBAD_CASE=$n -c ./tests/signatures.c -o "$r/bad.o" >"$r/ndk-bad$n.log" 2>&1;then exit 1;fi
    grep -E 'error:.*(wrong callback signature|too many callback arguments|too few arguments|too many arguments|incompatible pointer)' "$r/ndk-bad$n.log"
done
# Optional stock NDK probe for retesting a future runtime or firmware.
if test "${MFIO_NOMAD_TSAN:-0}" = 1; then
    mkdir "$r/tsan"
    cp "$rt/libclang_rt.tsan-aarch64-android.so" "$r/tsan/"
    "$cc" $opts -fsanitize=thread -fno-omit-frame-pointer ./tests/nomad/threads.c -o "$r/tsan/threads"
    "$cc" $opts -fsanitize=thread -fno-omit-frame-pointer ./mapped_file_io.c ./tests/batch.c -ldl -o "$r/tsan/batch"
fi
cp ./tests/nomad/run.sh "$r/"
