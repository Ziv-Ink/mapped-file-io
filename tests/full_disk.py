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
    if not ntfs:
        os.environ["MFIO_SIGNAL_LOCK_PATH"] = str(Path(".mfio.lock").absolute())
    original = b"A" * (2 * 1024 * 1024)
    source, backup, filler = map(Path, ("source.bin", "saved.bin", "filler"))
    for mode in ("--full-backup", "--full-grow"):
        source.write_bytes(original)
        # Allow a partial backup or exactly one complete backup respectively.
        allowance = 4096 if mode == "--full-backup" else len(original) + 256 * 1024
        with filler.open("xb", buffering=0) as file:
            if ntfs:
                # Leave space for NTFS metadata as well as the backup data.
                fill_ntfs(file, allowance + 64 * 1024)
            else:
                os.posix_fallocate(file.fileno(), 0, free_bytes() - allowance)
        result = subprocess.run([probe, mode, str(source.absolute())], check=True, timeout=15,
                                stdout=subprocess.PIPE, text=True).stdout.strip()
        if not ntfs and mode == "--full-grow":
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
            assert not backup.exists() or backup.stat().st_size <= len(original)
        else:
            assert result == "unconfirmed"
            data = source.read_bytes()
            if ntfs:
                assert data == original or len(data) == len(original) + 256 * 1024
            else:
                assert len(data) == len(original) + 256 * 1024
                assert data[-4096:] == b"\0" * 4096
            assert backup.read_bytes() == bytes(256 * 1024) + original
        filler.unlink()
        retained = Path("recovery.bin")
        if backup.exists():
            backup.rename(retained)
        subprocess.run([probe, "--reuse", str(source.absolute())], check=True, timeout=10)
        assert source.read_bytes()[0:1] == b"!"
        source.unlink()
        retained.unlink(missing_ok=True)
        print(f"{mode}: observed ENOSPC, source {result}, verified files and reacquired the writer lock")


if sys.argv[1] == "--mounted":
    exercise(sys.argv[2])
else:
    with tempfile.TemporaryDirectory() as mount:
        subprocess.run([sys.argv[1], "--ro-bind", "/", "/", "--size", str(capacity),
                        "--tmpfs", mount, "--chdir", mount, "--", sys.executable,
                        str(Path(__file__).resolve()), "--mounted", sys.argv[2]], check=True)
