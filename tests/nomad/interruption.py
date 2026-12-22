"""Run against deployed Nomad executables. Use an existing disposable shared test root."""
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import uuid


def checked(result, context):
    if not result:
        raise RuntimeError(context)


def shell(command, code=0):
    result = subprocess.run(adb + ["shell", command], timeout=45, capture_output=True, text=True)
    checked(result.returncode == code, (command, result.returncode, result.stderr, result.stdout))
    return result.stdout.strip()


def verify(name, contents):
    digest = shell(f"sha256sum {work}/{name}").split()[0]
    checked(digest == hashlib.sha256(contents).hexdigest(), name)


def test_copy():
    original = bytes(range(256)) * 12288
    with tempfile.TemporaryDirectory() as host:
        sample = Path(host, "source.bin")
        sample.write_bytes(original)

        def seed():
            subprocess.run(adb + ["push", str(sample), work + "/source.bin"], check=True, timeout=45)

        def run(mode, code=0):
            shell(f"cd {work} && {env} && {probe} {mode} {work}/source.bin", code)

        seed()
        run("copy", 71)
        verify("source.bin", original)
        verify("saved.bin", b"B" + bytes(len(original) - 2))
        shell(f"rm {work}/saved.bin")
        run("copy_error")
        verify("saved.bin", b"B" + original[2:])
        shell(f"rm {work}/saved.bin")
        verify("source.bin", original)
        for mode, code in [("ready", 72), ("editing", 73), ("dirsync_error", 0), ("confirmed", 74)]:
            run(mode, code)
            verify("saved.bin", b"B" + original[2:])
            verify("source.bin", b"B" + original[2:] if mode == "confirmed" else original)
            shell(f"rm {work}/saved.bin")
        seed()
        run("complete")
        verify("source.bin", b"B" + original[2:])
        shell(f"cd {work} && test ! -e saved.bin && rm source.bin")
    print(profile, "PASS interrupted piece, copy error, sync, pre/post confirmation")


def test_commit(phase, expected, backup):
    command = (f"cd {work} && printf abcdefgh >source.bin && {env} && echo $$ && "
               f"exec {probe} --stop-commit {phase} {work}/source.bin")
    with subprocess.Popen(adb + ["shell", "-T", command], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as writer:
        pid = int(writer.stdout.readline().strip())
        checked(writer.stdout.readline().strip() == phase, phase)
        # Kill only the disposable writer paused inside this exact build.
        shell(f'test "$(readlink /proc/{pid}/exe)" = "{probe}" && kill -9 {pid}')
        checked(writer.wait(timeout=15) != 0, phase)
    verify("source.bin", expected)
    verify("saved.bin", backup)
    shell(f"cd {work} && mv saved.bin for-inspection.bin")
    shell(f"cd {work} && {env} && {probe} --reuse {work}/source.bin")
    verify("source.bin", b"!" + expected[1:])
    shell(f"cd {work} && rm source.bin for-inspection.bin")
    print(profile, phase, "PASS recovered bytes and lock reuse")


if __name__ == "__main__":
    serial, root, shared = sys.argv[1:]
    adb = ["adb", "-s", serial]
    for path in (root, shared):
        checked(re.fullmatch(r"/[a-zA-Z0-9_./-]+", path) and ".." not in path.split("/"), path)
    work = shared + "/interrupt-" + uuid.uuid4().hex
    shell("mkdir " + work)
    for profile in ("regular", "asan"):
        probe = root + "/" + profile + "/failures"
        env = (f"export LD_LIBRARY_PATH={root}/{profile} ASAN_OPTIONS=handle_sigbus=0:halt_on_error=1 "
               f"UBSAN_OPTIONS=halt_on_error=1 MFIO_SIGNAL_LOCK_PATH={root}/guard.lock")
        test_copy()
        original, staged = b"abcdefgh", b"abXcdeYfgh"
        for point, source, backup in [
            ("backup_created", original, b""),
            ("backup_resized", original, bytes(10)),
            ("backup_building", original, bytes(10)),
            ("backup_piece", original, b"abX" + bytes(7)),
            ("copy", original, staged),
            ("backup_synced", original, staged),
            ("after_resize", original + bytes(2), staged),
            ("between_moves", staged, staged),
            ("before_flush", staged, staged),
            ("source_synced", staged, staged),
        ]:
            test_commit(point, source, backup)
    shell("rmdir " + work)
