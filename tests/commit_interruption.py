"""Kill a writer at a known boundary and inspect both files before recovery."""
import os
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

original, staged = b"abcdefgh", b"abXcdeYfgh"
cases = [
    ("backup_created", original, b""),
    ("backup_resized", original, bytes(len(staged))),
    ("backup_building", original, bytes(len(staged))),
    ("backup_piece", original, b"abX" + bytes(7)),
    ("copy", original, staged),
    ("backup_synced", original, staged),
    ("after_resize", original + bytes(2), staged),
    ("between_moves", staged, staged),
    ("before_flush", staged, staged),
    ("source_synced", staged, staged),
]
previous = b"previous confirmed save"
trials = [(phase, src, saved, False) for phase, src, saved in cases]
trials.extend((phase, original, previous, True) for phase in
              ("backup_created", "backup_resized", "backup_piece", "copy", "backup_replace"))
trials.append(("backup_synced", original, staged, True))
for phase, source_bytes, backup_bytes, replacing in trials:
    with tempfile.TemporaryDirectory() as work:
        source, backup = Path(work, "original.bin"), Path(work, "saved.bin")
        source.write_bytes(original)
        if replacing:
            backup.write_bytes(previous)
        with subprocess.Popen([sys.argv[1], "--stop-commit", phase, str(source)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as writer:
            try:
                assert writer.stdout.readline().strip() == phase.encode(), phase
            finally:
                writer.kill()
                writer.wait(timeout=10)
            assert writer.returncode == -signal.SIGKILL if os.name == "posix" else writer.returncode != 0
        assert source.read_bytes() == source_bytes, (phase, source.read_bytes())
        assert backup.read_bytes() == backup_bytes, (phase, backup.read_bytes())
        moved = Path(work, "for-inspection.bin")
        backup.rename(moved)
        subprocess.run([sys.argv[1], "--reuse", str(source)], cwd=work, check=True, timeout=10)
        assert source.read_bytes() == b"!" + source_bytes[1:]
        assert moved.read_bytes() == backup_bytes
        print(phase, "replacement" if replacing else "fresh", "PASS")
