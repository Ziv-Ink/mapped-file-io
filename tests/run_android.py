"""Run an Android cross-build on a device with disposable binary and data directories."""

import argparse
from pathlib import Path
import shlex
import subprocess
import sys
import uuid

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("build", type=Path)
parser.add_argument("--serial", required=True)
parser.add_argument("--exec-root", required=True, help="Writable executable directory")
parser.add_argument("--data-root", required=True, action="append", help="Repeat for additional filesystems")
parser.add_argument("--backup-root", required=True, help="Filesystem supporting durable pathname publication")
args = parser.parse_args()
adb = ["adb", "-s", args.serial]

def shell(*command, timeout=180):
    subprocess.run(adb + ["shell", shlex.join(map(str, command))], check=True, timeout=timeout)

def run(directory, program, *arguments):
    # The device shell needs a working directory for relative pathname fixtures.
    invocation = "cd " + shlex.quote(directory) + " && exec " + shlex.join([program, *arguments])
    shell("sh", "-c", invocation)

def main():
    suffix = "mapped-file-io-" + uuid.uuid4().hex
    bindir = args.exec_root.rstrip("/") + "/" + suffix + "-bin"
    roots = [p.rstrip("/") + "/" + suffix for p in args.data_root]
    tests = args.build / "tests"
    executables = sorted(p for p in tests.glob("mapped_io_test_*") if p.is_file())
    if not executables:
        parser.error("no Android test executables found in this build")
    loader = tests / "loader"
    plugins = [f"libmapped_io_{name}_plugin.so" for name in ("first", "second", "invalid")]
    assets = executables + [loader / "mapped_io_loader_test"] + [loader / name for name in plugins]
    admission_plugins = ["libmapped_io_admission_a.so", "libmapped_io_admission_b.so"]
    assets.extend([loader / "mapped_io_admission_test", *(loader / name for name in admission_plugins)])
    backup = args.backup_root.rstrip("/") + "/" + suffix + "-backups"
    created = []
    failures = []
    passed = 0
    skipped = 0
    def case(label, cwd, program, *params):
        nonlocal passed, skipped
        shell("mkdir", "-m", "700", cwd)
        try:
            run(cwd, bindir + "/" + program, *params)
            passed += 1
            print("PASS", label, flush=True)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
            if isinstance(exc, subprocess.CalledProcessError) and exc.returncode == 77:
                skipped += 1
                print("SKIP", label, "unsupported capability", flush=True)
                return
            failures.append(label)
            print("FAIL", label, str(exc), flush=True)
    try:
        for root in [bindir, backup, *roots]:
            shell("mkdir", "-m", "700", root)
            created.append(root)
        subprocess.run(adb + ["push", *map(str, assets), bindir + "/"], check=True)
        for asset in assets:
            shell("chmod", "700", bindir + "/" + asset.name)
        for root in roots:
            for exe in executables:
                cwd = root + "/" + exe.name
                # Even fixtures which use temp_directory_path receive an explicit data root.
                destination = backup + "/" + str(roots.index(root)) + "-" + exe.name
                shell("mkdir", "-m", "700", destination)
                case(cwd, cwd, exe.name, cwd, cwd if exe.name.endswith("_backup_fd") else destination)
            for mode in ("executable_first", "plugin_first", "two_plugins", "concurrent", "invalid_layout", "invalid_size"):
                cwd = root + "/loader-" + mode
                case(cwd, cwd, "mapped_io_loader_test", mode, *(bindir + "/" + p for p in plugins))
            for mode in ("locks", *(f"nested{i}" for i in range(6))):
                cwd = root + "/admission-" + mode
                case(cwd, cwd, "mapped_io_admission_test", mode, *(bindir + "/" + p for p in admission_plugins))
        for src in roots:
            for dst in roots:
                if src != dst:
                    cwd = src + "/cross-backup-" + str(roots.index(dst))
                    case(cwd, cwd,"mapped_io_test_backup_fd",cwd,dst)
    finally:
        for root in reversed(created):
            shell("rm", "-r", root)
    print(f"{passed} passed, {skipped} skipped, {len(failures)} failed", flush=True)
    return 1 if failures else 0

if __name__ == "__main__":
    sys.exit(main())
