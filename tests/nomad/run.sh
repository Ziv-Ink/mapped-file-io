#!/system/bin/sh
# Use new, absolute scratch directories. The first contains the build
# output on executable storage. The second holds shared-storage fixtures.
set -eu
root=${1:?private executable directory}
shared=${2:?shared test directory}
rounds=${MFIO_FAULT_ROUNDS:-1}
case "$rounds" in ''|*[!0-9]*) echo "Invalid MFIO_FAULT_ROUNDS" >&2; exit 2;; esac
test "$rounds" -gt 0 || exit 2
export MFIO_SIGNAL_LOCK_PATH="$root/guard.lock"
for profile in regular asan;do
 bin="$root/$profile"
 chmod +x "$bin"/batch "$bin"/mixed_edits "$bin"/failures "$bin"/posix "$bin"/signatures "$bin"/generations "$bin"/peer_host "$bin"/copy_host "$bin"/omp "$bin"/resources
 chmod +x "$bin"/guard_test "$bin"/optimized "$bin"/snapshot
 export LD_LIBRARY_PATH=$bin ASAN_OPTIONS=handle_sigbus=0:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1
 for kind in local sdcard;do
   if [ "$kind" = local ];then cd "$bin";else cd "$shared";fi
   echo "BEGIN $profile $kind $PWD"
   for m in api reusable invalid read_only reads edits backup atomic metadata concurrency large_pool fault;do "$bin"/batch "$m";done
   "$bin"/mixed_edits
   "$bin"/mixed_edits wide
   "$bin"/optimized
   if [ "$kind" = sdcard ];then "$bin"/snapshot --shared;else "$bin"/snapshot;fi
   for m in allocation data_unlock unmap retire_read backup_transfer;do "$bin"/resources "$m";done
   "$bin"/failures
   "$bin"/failures write_pool
   "$bin"/failures lifetime
   "$bin"/failures ranges
   "$bin"/failures work
   "$bin"/signatures
   echo "PASS signatures"
   for m in same_page_truncation same_size_regrowth external_truncation replace_read permissions replay; do
      if [ "$kind" = sdcard ] && [ "$m" = permissions ];then continue;fi
      "$bin"/posix "$m"
   done
   "$bin"/omp openmp
   i=0
   while [ "$i" -lt "$rounds" ];do
      i=$((i+1))
      echo "Fault round $i of $rounds"
      "$bin"/posix drain
      "$bin"/posix simultaneous
      "$bin"/peer_host "$bin"/libpeer_a.so "$bin"/libpeer_b.so
   done
   for mode in same different backup;do "$bin"/copy_host "$bin"/libcopy_a.so "$bin"/libcopy_b.so "$mode";done
   if test "$kind" = local;then
      for mode in executor restore_write;do "$bin"/guard_test "$mode";done
      "$bin"/copy_host "$bin"/libcopy_a.so "$bin"/libcopy_b.so symlink
      "$bin"/generations "$bin"/libgeneration.so
   fi
   echo "PASS $profile $kind"
 done
done

if [ ! -d "$root/tsan" ];then
    echo "Stock Android TSan probe was not requested"
    exit 0
fi
cd "$root/tsan"
export LD_LIBRARY_PATH=$PWD TSAN_OPTIONS=handle_sigbus=0:halt_on_error=1
chmod +x threads batch
# A failed control must never count as a passing TSan run.
rc=0
./threads || { rc=$?; echo "TSan control failed ($rc)" >&2; }
./batch backup || { rc=$?; echo "TSan test failed ($rc)" >&2; }
exit "$rc"
