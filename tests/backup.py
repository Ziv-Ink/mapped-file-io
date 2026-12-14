"""Inspect both files after abrupt process exit at each backup handoff."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

original = bytes(range(256)) * 12288
cases = [("copy", 71), ("copy_error", 0), ("ready", 72), ("editing", 73), ("complete", 0)]
if os.name == "posix":
    cases.append(("dirsync_error", 0))
for mode, code in cases:
    with tempfile.TemporaryDirectory() as work:
        folder = Path(work) / "files"
        folder.mkdir()
        path = folder / "source.bin"
        saved = folder / "saved.bin"
        path.write_bytes(original)
        result = subprocess.run([sys.argv[1], mode, str(path)], cwd=work, timeout=30)
        assert result.returncode == code, (mode, result.returncode)
        if mode in ("copy", "copy_error"):
            assert path.read_bytes() == original
            partial = saved.read_bytes()
            assert partial[:1 << 20] == original[:1 << 20] and partial != original
        else:
            assert saved.read_bytes() == original
            expected = {"ready": original, "editing": original, "dirsync_error": original,
                        "complete": b"B" + original[2:]}[mode]
            assert path.read_bytes() == expected
        if mode == "dirsync_error":
            subprocess.run([sys.argv[1], "--reuse", str(path)], check=True, timeout=10)
            assert path.read_bytes() == b"!" + original[1:]
