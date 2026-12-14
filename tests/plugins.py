"""Exercise a pinned owner through independently linked modules."""
import _ctypes
import ctypes
import os
import mmap
import sys
import tempfile
import threading
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

observe = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_size_t)
empty = observe()
OK, IO_ERROR, FAULT, NESTED, UNAVAILABLE = range(5)


def load(path):
    lib = ctypes.CDLL(path, use_last_error=os.name == "nt")
    lib.plugin_read.argtypes = [ctypes.c_char_p, observe]
    lib.plugin_patch.argtypes = [ctypes.c_char_p, ctypes.c_uint8]
    for name in ("plugin_fault", "plugin_early", "plugin_resize", "plugin_atomic",
                 "plugin_empty_write", "plugin_control"):
        getattr(lib, name).argtypes = [ctypes.c_char_p]
    return lib


def check(mode, libs, directory):
    first, second = map(load, libs[:2])
    path = directory / "note"
    path.write_bytes(b"x" * 8192)
    name = os.fsencode(path)
    if mode == "race":
        barrier = threading.Barrier(2)

        def reader(lib):
            barrier.wait(5)
            return lib.plugin_read(name, empty)

        with ThreadPoolExecutor(2) as threads:
            assert list(threads.map(reader, (first, second))) == [OK, OK]
    else:
        assert first.plugin_read(name, empty) == OK

    assert load(libs[3]).plugin_read(name, empty) == UNAVAILABLE

    recorded = []
    entered = threading.Event()
    release = threading.Event()

    @observe
    def hold(address, size):
        recorded.append((address, size, second.plugin_patch(name, 99)))
        entered.set()
        release.wait(5)

    other_view = []

    @observe
    def inspect(address, size):
        other_view.append((address, size))

    with ThreadPoolExecutor(2) as threads:
        reading = threads.submit(first.plugin_read, name, hold)
        assert entered.wait(5)
        assert second.plugin_read(name, inspect) == OK
        assert recorded == [(*other_view[0], NESTED)]
        writing = threads.submit(second.plugin_patch, name, 65)
        try:
            writing.result(timeout=0.1)
        except TimeoutError:
            pass
        else:
            raise AssertionError("writer entered while another plugin held a read")
        release.set()
        assert reading.result() == writing.result() == OK

    assert path.read_bytes()[0] == 65
    if os.name == "nt":
        _ctypes.FreeLibrary(first._handle)
    else:
        _ctypes.dlclose(first._handle)
    del first
    third = load(libs[2])
    assert third.plugin_early(name) == OK
    assert third.plugin_control(name) == OK
    before = path.stat().st_mtime_ns
    assert third.plugin_empty_write(name) == OK
    assert path.stat().st_mtime_ns == before
    if os.name == "nt":
        for unrelated in (third.plugin_unrelated, third.plugin_unrelated_across_frame):
            unrelated.argtypes = [ctypes.c_char_p]
            assert unrelated(name) == -1
            assert third.plugin_read(name, empty) == OK
            assert third.plugin_empty_write(name) == OK
        third.plugin_erase_all.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
        with path.open("rb") as external, mmap.mmap(external.fileno(), 0, access=mmap.ACCESS_READ):
            result = third.plugin_erase_all(name, 8192)
            assert result == IO_ERROR, (result, ctypes.get_last_error(), path.stat().st_size)
        assert path.stat().st_size == 8192
    assert second.plugin_resize(name) == OK
    assert third.plugin_atomic(name) == OK
    assert path.read_bytes()[:6] == b"ab1234"
    for _ in range(2):
        assert third.plugin_fault(name) == FAULT
        if os.name != "nt":
            path.write_bytes(b"renewed")
    assert second.plugin_read(name, empty) == OK


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        check(sys.argv[1], sys.argv[2:], Path(directory))
    if os.getenv("MAPPED_FILE_IO_CHECK_PLUGIN_LEAKS"):
        # Check while the Python host is alive. Its shutdown allocations would
        # otherwise be reported alongside leaks from the plugin operations.
        check_leaks = ctypes.CDLL(None).__lsan_do_leak_check
        check_leaks.argtypes = []
        check_leaks.restype = None
        check_leaks()
