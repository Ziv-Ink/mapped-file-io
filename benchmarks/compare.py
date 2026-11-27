"""Run alternating, checksum-checked pairs from one native CMake build."""
import argparse
import csv
import hashlib
import io
import json
import platform
import re
import statistics
import subprocess
from pathlib import Path


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def positive(value):
    integer = int(value)
    if integer < 1:
        raise argparse.ArgumentTypeError("a positive count is required")
    return integer


def run(binary, args):
    command = [str(binary.resolve()), str(args.fixture_root.resolve()), str(args.samples), str(args.warmups)]
    result = subprocess.run(command, check=True, stdout=subprocess.PIPE, text=True)
    rows = list(csv.DictReader(io.StringIO(result.stdout)))
    if not rows or list(rows[0]) != ["workload", "sample", "operations", "elapsed_ns", "checksum"]:
        raise ValueError("unexpected benchmark output")
    return rows


def write_csv(path, rows):
    with path.open("w", newline="", encoding="utf-8") as output:
        writer = csv.DictWriter(output, rows[0])
        writer.writeheader()
        writer.writerows(rows)


def build_settings(build):
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    values = dict(re.findall(r"^([A-Za-z0-9_]+):[A-Z]+=(.*)$", cache, re.M))
    keys = ("CMAKE_BUILD_TYPE", "CMAKE_GENERATOR", "CMAKE_CXX_FLAGS", "CMAKE_CXX_FLAGS_RELEASE",
            "CMAKE_EXE_LINKER_FLAGS", "CMAKE_EXE_LINKER_FLAGS_RELEASE", "CMAKE_INTERPROCEDURAL_OPTIMIZATION",
            "CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE", "CMAKE_MSVC_RUNTIME_LIBRARY")
    settings = {k: values[k] for k in keys if k in values}
    settings["compiler"] = Path(values.get("CMAKE_CXX_COMPILER", "unspecified")).name
    files = sorted(build.glob("CMakeFiles/*/CMakeCXXCompiler.cmake"))
    if files:
        definition = files[-1].read_text(encoding="utf-8")
        for key in ("CMAKE_CXX_COMPILER_ID", "CMAKE_CXX_COMPILER_VERSION",
                    "CMAKE_CXX_COMPILER_ARCHITECTURE_ID"):
            match = re.search(r'set\(' + key + r' "([^"]+)"\)', definition)
            if match:
                settings[key] = match.group(1)
    return settings


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("archive", "reference", "reference-source", "build-dir", "fixture-root", "output-dir"):
        parser.add_argument("--" + option, type=Path, required=True)
    parser.add_argument("--filesystem", required=True, help="filesystem type of the fixture root")
    parser.add_argument("--route", required=True, help="local volume or other storage route")
    parser.add_argument("--config", default="Release", help="configuration of the supplied executables")
    parser.add_argument("--pairs", type=positive, default=7)
    parser.add_argument("--samples", type=positive, default=5)
    parser.add_argument("--warmups", type=int, default=2)
    args = parser.parse_args()
    if args.warmups < 0:
        parser.error("warmups must be nonnegative")
    args.output_dir.mkdir(parents=True, exist_ok=False)
    module = Path(__file__).resolve().parent.parent
    files = [*module.glob("src/*.cpp"), *module.glob("include/*.hpp"), module / "CMakeLists.txt",
             *module.glob("benchmarks/*.cpp"), module / "benchmarks/fixture.hpp",
             module / "benchmarks/CMakeLists.txt", Path(__file__).resolve()]
    manifest = {
        "platform": platform.system(), "release": platform.release(), "arch": platform.machine(),
        "filesystem": args.filesystem, "route": args.route, "configuration": args.config,
        "build": build_settings(args.build_dir),
        "sha256": {str(f.relative_to(module)): digest(f) for f in sorted(files)},
        "reference_source_sha256": digest(args.reference_source),
        "binary_sha256": {"archive": digest(args.archive), "reference": digest(args.reference)},
        "pairs": args.pairs, "measured_samples_per_process": args.samples,
        "warmups_per_workload": args.warmups, "first_access_samples": 1,
        "cache": "fresh process per variant, OS page cache warmed by fixture writes, no OS cache flush",
        "read_fixture_bytes": 8 * 1024 * 1024,
        "write_fixture_bytes": [1024 * 1024, 8 * 1024 * 1024],
    }
    raw, order, by_case = [], [], {}
    signatures = None
    inode = None
    for pair in range(args.pairs):
        variants = [("reference", args.reference), ("archive", args.archive)]
        if pair % 2:
            variants.reverse()
        for position, (variant, binary) in enumerate(variants):
            rows = run(binary, args)
            identity = (args.fixture_root / "mapped-file-io-timing" / "read.bin").stat()
            if inode is None:
                inode = (identity.st_dev, identity.st_ino)
            if inode != (identity.st_dev, identity.st_ino):
                raise ValueError("fixture identity changed between processes")
            values = [(r["workload"], r["sample"], r["operations"], r["checksum"]) for r in rows]
            if signatures is None:
                signatures = values
            if signatures != values:
                raise ValueError("workload / sample / operation / checksum mismatch")
            order.append({"pair": pair, "position": position, "variant": variant})
            for row in rows:
                raw.append({**order[-1], **row})
                if int(row["operations"]):
                    key = row["workload"], pair, variant
                    by_case.setdefault(key, []).append(int(row["elapsed_ns"]) / int(row["operations"]))
    manifest["read_fixture_sha256"] = digest(args.fixture_root / "mapped-file-io-timing" / "read.bin")
    write_csv(args.output_dir / "samples.csv", raw)
    write_csv(args.output_dir / "order.csv", order)
    summary = []
    for name in sorted({k[0] for k in by_case}):
        baseline, archive, changes = [], [], []
        for i in range(args.pairs):
            old = statistics.median(by_case[name, i, "reference"])
            new = statistics.median(by_case[name, i, "archive"])
            baseline.append(old)
            archive.append(new)
            changes.append(new - old)
        summary.append({"workload": name, "pairs": args.pairs,
                        "reference_median_ns_per_op": statistics.median(baseline),
                        "archive_median_ns_per_op": statistics.median(archive),
                        "paired_median_delta_ns_per_op": statistics.median(changes),
                        "min_paired_delta_ns_per_op": min(changes),
                        "max_paired_delta_ns_per_op": max(changes)})
    write_csv(args.output_dir / "summary.csv", summary)
    (args.output_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
