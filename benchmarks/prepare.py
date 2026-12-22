"""Instrument a temporary copy without changing I/O, validation or planning."""
import hashlib
from pathlib import Path
import shutil, sys
src,out=map(Path,sys.argv[1:])
out.mkdir(parents=True,exist_ok=True)
for name in ('mapped_file_io.h','mapped_file_io.c'):
    print(name,hashlib.sha256((src/name).read_bytes()).hexdigest())
for name in ("bench.c", "windows.cmd", "fixture.h"):
    shutil.copyfile(Path(__file__).with_name(name), out/name)
shutil.copyfile(src/'mapped_file_io.h',out/'mapped_file_io.h')
body=(src/'mapped_file_io.c').read_text()
def sub(old,new,n=1):
    global body
    assert body.count(old)==n,old
    body=body.replace(old,new)
# Intervals include successful calls only. All operations are synchronous.
sub('    op->status = preflight(op);','''    uint64_t before_plan = clock_ns();
    op->status = preflight(op);
    plan_time += clock_ns() - before_plan;''')
sub('    return flush_view_native(e->bytes + range.begin, length);','''    uint64_t before_flush = clock_ns();
    uint32_t rc = flush_view_native(e->bytes + range.begin, length);
    flush_time += clock_ns() - before_flush;
    return rc;''')
sub('    do { result = fsync(fd); } while (result && errno == EINTR);','''    uint64_t before_sync = clock_ns();
    do { result = fsync(fd); } while (result && errno == EINTR);
    if (!result) flush_time += clock_ns() - before_sync;''')
sub('    GetSystemTimeAsFileTime(&time);','    uint64_t before_sync = clock_ns();\n    GetSystemTimeAsFileTime(&time);')
sub('        return GetLastError();\n    return 0;\n}\n\nstatic bool atomic_supported','        return GetLastError();\n    flush_time += clock_ns() - before_sync;\n    return 0;\n}\n\nstatic bool atomic_supported')
(out/'engine.inc').write_text(body)
