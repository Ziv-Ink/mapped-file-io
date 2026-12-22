#!/bin/sh
# Usage: sh tests/coverage.sh NEW_BUILD_DIRECTORY [extra CMake options]
# Select matching Clang, llvm-profdata and llvm-cov with the variables below.
set -eu
lib=$(cd "$(dirname "$0")/.." && pwd)
mkdir "${1:?supply a fresh coverage directory}"
out=$(cd "$1" && pwd)
shift
mkdir "$out/profiles"
cmake -S "$lib" -B "$out" -DCMAKE_C_COMPILER="${CC:-clang}" \
    -DCMAKE_BUILD_TYPE=Debug -DMAPPED_FILE_IO_STRICT_WARNINGS=ON \
    '-DCMAKE_C_FLAGS=-fprofile-instr-generate -fcoverage-mapping -fprofile-update=atomic' "$@"
cmake --build "$out" --parallel
LLVM_PROFILE_FILE="$out/profiles/%m-%p.profraw" \
    ctest --test-dir "$out" --output-on-failure --no-tests=error
"${LLVM_PROFDATA:-llvm-profdata}" merge -sparse "$out"/profiles/*.profraw -o "$out/merged.profdata"

# Include separately linked copies of the library in executables and modules.
set -- -instr-profile="$out/merged.profdata"
for binary in "$out"/*; do
    if [ -f "$binary" ] && [ -x "$binary" ]; then
        set -- "$@" -object "$binary"
    fi
done
set -- "$@" -sources "$lib/mapped_file_io.c"
cov=${LLVM_COV:-llvm-cov}
"$cov" report "$@" > "$out/coverage.txt"
"$cov" show "$@" -show-branches=count > "$out/branches.txt"
cat "$out/coverage.txt"
