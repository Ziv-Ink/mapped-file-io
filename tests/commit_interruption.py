"""Kill a writer at a known instruction boundary and reopen its files."""
import os
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

original = b"abcdefgh"
for phase in ("after_resize", "between_moves", "before_flush"):
    with tempfile.TemporaryDirectory() as work:
        source = Path(work, "original.bin")
        source.write_bytes(original)
        with subprocess.Popen([sys.argv[1], "--stop-commit", phase, str(source)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as writer:
            try:
                assert writer.stdout.readline().strip() == phase.encode(), phase
            finally:
                writer.kill()
                writer.wait(timeout=10)
            if os.name == "posix":
                assert writer.returncode == -signal.SIGKILL
            else:
                assert writer.returncode != 0

        assert Path(work, "saved.bin").read_bytes() == original
        interrupted = source.read_bytes()
        assert len(interrupted) == 10
        if phase == "after_resize":
            assert interrupted[:8] == original
        elif phase == "between_moves":
            assert interrupted == b"abcdefgfgh"
        else:
            assert interrupted == b"abXcdeYfgh"
        subprocess.run([sys.argv[1], "--reuse", str(source)], check=True, timeout=10)
        assert source.read_bytes() == b"!" + interrupted[1:]
        print(f"{phase}: original backup verified and fresh writer acquired the lock")
