"""Inspect both files after failure or process exit at each stage boundary."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

original = bytes(range(256)) * 12288
staged = b"B" + original[2:]
cases = [
    ("copy", 71),
    ("copy_error", 0),
    ("ready", 72),
    ("editing", 73),
    ("confirmed", 74),
    ("complete", 0),
]
if os.name == "posix":
    cases.append(("dirsync_error", 0))
for mode, code in cases:
    with tempfile.TemporaryDirectory() as work:
        folder = Path(work, "files")
        folder.mkdir()
        path, saved = folder / "source.bin", folder / "saved.bin"
        path.write_bytes(original)
        result = subprocess.run([sys.argv[1], mode, str(path)], cwd=work, timeout=30)
        assert result.returncode == code, (mode, result.returncode)
        assert path.read_bytes() == (staged if mode in ("confirmed", "complete") else original)
        if mode == "copy":
            assert saved.read_bytes() == b"B" + bytes(len(staged) - 1)
        elif mode == "complete":
            assert not saved.exists()
        else:
            assert saved.read_bytes() == staged
        if saved.exists():
            saved.rename(folder / "for-inspection.bin")
            subprocess.run([sys.argv[1], "--reuse", str(path)], cwd=work, check=True, timeout=10)
            expected = staged if mode == "confirmed" else original
            assert path.read_bytes() == b"!" + expected[1:]
        print(mode, "PASS")

# An ordinary error must leave the previous image and no temporary sibling.
for mode in ("copy_error", "backup_sync", "replace_error"):
    with tempfile.TemporaryDirectory() as work:
        path, saved = Path(work, "source.bin"), Path(work, "saved.bin")
        path.write_bytes(original)
        saved.write_bytes(b"previous")
        subprocess.run([sys.argv[1], mode, str(path)], cwd=work, check=True, timeout=30)
        assert path.read_bytes() == original and saved.read_bytes() == b"previous"
        assert set(Path(work).iterdir()) == {path, saved}

# A failed discard must be observable at close without hiding the staging error.
for mode in ("discard_error", "discard_error_keep"):
    with tempfile.TemporaryDirectory() as work:
        path, saved = Path(work, "source.bin"), Path(work, "saved.bin")
        path.write_bytes(original)
        saved.write_bytes(b"previous")
        subprocess.run([sys.argv[1], mode, str(path)], cwd=work, check=True, timeout=30)
        assert path.read_bytes() == original and saved.read_bytes() == b"previous"
        pending, = Path(work).glob(".mfio-*.tmp")
        assert pending.read_bytes() == staged
