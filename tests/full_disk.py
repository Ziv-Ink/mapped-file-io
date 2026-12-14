"""Exercise storage exhaustion on a disposable Linux tmpfs or Windows NTFS VHD."""
import errno
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

capacity = 8 * 1024 * 1024


def free_bytes():
    fs = os.statvfs(".")
    return fs.f_bavail * fs.f_frsize


def fill_ntfs(file, allowance):
    block = bytes(64 * 1024)
    while file.tell() < 64 * 1024 * 1024:
        try:
            file.write(block)
        except OSError as error:
            if error.errno != errno.ENOSPC:
                raise
            break
    else:
        raise RuntimeError("expected the disposable NTFS volume to run out of space")
    file.truncate(file.tell() - allowance)
    os.fsync(file.fileno())


def exercise(probe):
    ntfs = os.name == "nt"
    if ntfs:
        total = shutil.disk_usage(".").total
        if not (32 * 1024 * 1024 < total <= 64 * 1024 * 1024):
            raise RuntimeError("expected the disposable 64 MiB VHD")
    else:
        fs = os.statvfs(".")
        if fs.f_blocks * fs.f_frsize != capacity or os.stat(".").st_dev == os.stat("..").st_dev:
            raise RuntimeError("expected an isolated 8 MiB tmpfs")
    if any(Path(".").iterdir()):
        raise RuntimeError("expected an empty test directory")
    original = b"A" * (2 * 1024 * 1024)
    source, backup, filler = map(Path, ("source.bin", "saved.bin", "filler"))
    for mode in ("--full-backup", "--full-grow"):
        source.write_bytes(original)
        # Allow a partial backup or exactly one complete backup respectively.
        allowance = 4096 if mode == "--full-backup" else len(original)
        with filler.open("xb", buffering=0) as file:
            if ntfs:
                # Leave space for NTFS metadata as well as the backup data.
                fill_ntfs(file, allowance + 64 * 1024)
            else:
                os.posix_fallocate(file.fileno(), 0, free_bytes() - allowance)
        result = subprocess.run([probe, mode, str(source.absolute())], check=True, timeout=15,
                                stdout=subprocess.PIPE, text=True).stdout.strip()
        if not ntfs:
            assert free_bytes() == 0
            with open("space-probe", "wb", buffering=0) as file:
                try:
                    file.write(b"x")
                except OSError as error:
                    assert error.errno == errno.ENOSPC
                else:
                    raise AssertionError("the filesystem still accepted data")
            Path("space-probe").unlink()
        if mode == "--full-backup":
            assert result == "unchanged" and source.read_bytes() == original
            assert backup.read_bytes() != original
        else:
            if result == "partial":
                assert source.stat().st_size == len(original) + 256 * 1024
            else:
                assert ntfs and result == "unchanged" and source.read_bytes() == original
            assert backup.read_bytes() == original
        filler.unlink()
        subprocess.run([probe, "--reuse", str(source.absolute())], check=True, timeout=10)
        assert source.read_bytes()[0:1] == b"!"
        source.unlink()
        backup.unlink()
        print(f"{mode}: observed ENOSPC, source {result}, verified files and reacquired the writer lock")


if sys.argv[1] == "--mounted":
    exercise(sys.argv[2])
else:
    with tempfile.TemporaryDirectory() as mount:
        subprocess.run([sys.argv[1], "--ro-bind", "/", "/", "--size", str(capacity),
                        "--tmpfs", mount, "--chdir", mount, "--", sys.executable,
                        str(Path(__file__).resolve()), "--mounted", sys.argv[2]], check=True)
