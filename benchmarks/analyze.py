"""Audit portable runs and build the comparison, using only the standard library."""
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path
from statistics import median
import sys

MIB = 1 << 20
MAPPED = ("growth", "reserve", "reuse", "reserve_reuse")


def cases():
    for session in ("open", "keep"):
        for pattern in ("read_sorted", "read_shuffled"):
            for n in (1, 8, 64, 512, 4096):
                for threads in ((1, 4) if n >= 64 else (1,)):
                    yield (pattern, n, MIB, threads, session), ("stdio", *MAPPED), 10
        for pattern in ("sorted", "shuffled", "overlap", "mixed"):
            for n in (64, 4096):
                yield (pattern, n, MIB, 1, session), ("stdio", "stdio_dual", *MAPPED), 6
        yield ("large", 1, MIB*20, 1, session), ("stdio", "stdio_dual", "growth", "reserve_reuse"), 4


def check(condition, context):
    if not condition:
        raise ValueError(context)


def summarize(path):
    platform = path.stem.removeprefix("port-")
    groups = defaultdict(dict)
    with path.open(newline="") as observations:
        for row in csv.DictReader(observations):
            pattern, session, method = (row[k] for k in ("pattern", "session", "method"))
            n, size, threads, r, slot, submit, plan, flush, total = (
                int(row[k]) for k in ("records", "size", "participants", "round", "slot",
                                     "submit_ns", "plan_ns", "flush_ns", "total_ns"))
            group = groups[pattern, n, size, threads, session]
            check((method, r) not in group, row)
            check(min(submit, plan, flush) >= 0 and total >= submit+plan+flush and total > flush, row)
            check((flush == 0) == pattern.startswith("read_"), row)
            check(method in MAPPED or submit == plan == 0, row)
            group[method, r] = dict(slot=slot, submit=submit, plan=plan, flush=flush,
                                    other=total-flush, total=total)
    for key, methods, count in cases():
        rows = groups.pop(key)
        rounds = range(1, count+1)
        slots = range(len(methods))
        check(set(rows) == {(m, r) for r in rounds for m in methods}, key)
        for r in rounds:
            check(sorted(rows[m, r]["slot"] for m in methods) == list(slots), (key, r))
        for method in methods:
            samples = [rows[method, r] for r in rounds]
            check(Counter(s["slot"] for s in samples) == Counter({i: count//len(methods) for i in slots}), key)
            rec = dict(platform=platform, **dict(zip(("pattern", "records", "bytes", "threads", "session"), key)),
                       method=method, rounds=count)
            for phase in ("submit", "plan", "flush", "other", "total"):
                rec[phase+"_us"] = round(median(s[phase] for s in samples)/1000, 4)
            for base in ("stdio", "stdio_dual"):
                for phase in ("total", "other"):
                    name = base+"_"+phase
                    paired = [rows[base, r][phase]/rows[method, r][phase] for r in rounds] if base in methods else []
                    rec[name+"_ratio"] = round(median(paired), 6) if paired else None
                    rec[name+"_wins"] = sum(x>1 for x in paired) if paired else None
            yield rec
    check(not groups, list(groups))


def main(root):
    data = []
    for path in sorted(root.glob("port-*.csv")):
        results = list(summarize(path))
        print(path.name, sum(row["rounds"] for row in results), "verified samples")
        data.extend(results)
    check(data, "No port-*.csv files")
    with (root/"summary.csv").open("w", newline="") as out:
        writer = csv.DictWriter(out, fieldnames=data[0], lineterminator="\n")
        writer.writeheader()
        writer.writerows(data)
    template = Path(__file__).with_name("viewer.html").read_text()
    (root/"comparison.html").write_text(template.replace("/*DATA*/", json.dumps(data, separators=(",", ":")).replace("<", r"\u003c")))


if __name__ == "__main__":
    main(Path(sys.argv[1]))
