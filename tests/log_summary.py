"""Sums up a log of the plugin (argument log=, or AVSLAVFI_LOG): one line per filter. See PREFETCH.md.

  python tests/log_summary.py file.log
"""
import collections, sys

TIMES = "fetch", "wait", "input", "open", "graph", "output"  # of a request, one after the other


def read(path):
    names, rows, columns = {}, collections.defaultdict(list), []
    for l in open(path, encoding="utf-8", errors="replace"):
        if l.startswith("# filter "):
            i, name = l[9:].rstrip("\n").split(": ", 1)
            names[i] = name
        elif l.startswith("filter,"):
            columns = l.rstrip("\n").split(",")
        elif l[0].isdigit():
            f = l.rstrip("\n").split(",")
            # (logs from before 2026-12-26 have no column fetch, and the copy of the output was made under the lock)
            rows[f[0]].append({"fetch": 0, "old": "fetch" not in columns, "kind": f[1], **dict(zip(columns[2:], map(int, f[2:])))})
    return names, rows


def summary(rows):
    """of one filter; times in ms per request"""
    n = len(rows)
    s = {k: sum(r[k] for r in rows) / n / 1000 for k in TIMES}
    begin = min(r["start"] for r in rows)
    end = max(r["start"] + sum(r[k] for k in TIMES) for r in rows)
    s["busy"] = sum(s[k] for k in ("input", "open", "graph") + ("output",) * rows[0]["old"]) * n * 1000 / max(end - begin, 1)  # lock held
    s["requests"], s["threads"] = n, len({r["thread"] for r in rows})
    s["made"], s["opens"] = sum(r["made"] for r in rows), sum(r["opens"] for r in rows)
    # made more often than asked for (frame 0 can be made before the log starts)
    s["twice"] = max(s["made"] - len({r["n"] for r in rows}), 0)
    order = sorted(rows, key=lambda r: r["start"] + r["fetch"] + r["wait"])  # as they got the lock
    top, s["late"], s["behind"] = -1, 0, 0
    for r in order:
        s["late"] += r["n"] < top
        s["behind"] = max(s["behind"], top - r["n"])
        top = max(top, r["n"])
    return s


HEAD = "requests threads  restarts  made  extra | out of order  furthest | ms/request: fetch   wait  input   open  graph output | lock held"


def line(s):
    return (f"{s['requests']:8} {s['threads']:7} {s['opens']:9} {s['made']:5} {s['twice']:6} | {s['late']:12} {s['behind']:9} |"
            f"{s['fetch']:18.2f} {s['wait']:6.1f} {s['input']:6.2f} {s['open']:6.2f} {s['graph']:6.2f} {s['output']:6.2f} | {s['busy']:8.0%}")


if __name__ == "__main__":
    names, rows = read(sys.argv[1])
    for i, name in names.items():
        print(f"filter {i}: {name[:150]}")
        for what, kinds in (("picture", "V"), ("sound", "A"), ("again for mvtools", "R")):
            part = [r for r in rows[i] if r["kind"] in kinds]
            if part:
                print(f"  {what}\n  {HEAD}\n  {line(summary(part))}")
