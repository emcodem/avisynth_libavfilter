"""What several graphs per filter would gain (PREFETCH.md, step 3), tried with a script: K times Lavfi on
SelectEvery(K, i), joined with Interleave. No change of the plugin.

  python tests/pool.py [--md5] [--repeat 1] [--prefetch 14] [--plugin dll] [case ...]

Times: one after the other, for an idle machine. fps is without the time of the source alone (host start included).
--md5: compares the pictures with those of one graph without Prefetch; good on a busy machine too.
"""
import argparse, concurrent.futures as cf, os, subprocess, time
import run_tests as t
from prefetch import AVS, full_speed, load

HD = ("1920x1080", "yuv420p")
UHD = ("3840x2160", "yuv420p10")
G = "gblur=sigma=8"


def f(graph):
    return lambda clip, threads: f'{clip}.Lavfi("{graph}", threads={threads})'


def scope(gpu):
    # (its number of threads is its own)
    return lambda clip, threads: f'{clip}.LavfiScope(type="nits", mode="HLG", gpu={gpu}, threads=0)'


# source, frames, steps: a function is a filter to be split, a string is AviSynth's own
CASES = {
    "gblur": (HD, 200, [f(G)]),
    "nlmeans": (HD, 16, [f("nlmeans=s=3")]),
    "bilateral": (HD, 96, [f("bilateral=sigmaS=3")]),
    "sab": (HD, 48, [f("sab")]),
    "chain4": (HD, 200, [f(G)] * 4),
    "between_avs": (HD, 200, [AVS, f(G), AVS]),
    "signalstats": (UHD, 96, [f("signalstats")]),
    "waveform": (UHD, 96, [f("format=yuv444p,waveform=mode=column:components=1:display=stack")]),
    "vectorscope": (UHD, 96, [f("scale=flags=neighbor,format=yuv444p,vectorscope=mode=color3")]),
    "scope_cpu": (UHD, 96, [scope("false")]),
    "scope_gpu": (UHD, 96, [scope("true")]),
}
NO_MD5 = {"scope_cpu", "scope_gpu"}  # the time code is made from t, which SelectEvery changes
ONLY_MD5 = {"waveform", "vectorscope"}  # small pictures: the run costs the host less than the source alone, no fps from that
CONFIGS = [(1, 0), (1, 1), (2, 1), (4, 1), (4, 4), (8, 1)]  # graphs, threads of each (0: automatic)


def script(case, k, threads, prefetch, frames, steps=True):
    (size, fmt), _, todo = CASES[case]
    s = f'Import("{t.ROOT}/samples/LavfiScope.avsi")\n' if case.startswith("scope") else ""
    s += f'LavfiSource("testsrc2=s={size}:r=50,format={fmt}", frames=8).Loop({frames // 8 + 1}).Trim(0,{frames - 1})\n'
    for step in todo if steps else []:
        if isinstance(step, str):
            s += step + "\n"
        elif k == 1:
            s += step("last", threads) + "\n"
        else:
            s += "c = last\nInterleave(" + ", ".join(step(f"c.SelectEvery({k},{i})", threads) for i in range(k)) + ")\n"
    return s + (f"Prefetch({prefetch})" if prefetch else "")


def seconds(name, text):
    file = t.OUT / f"{name}.avs"
    file.write_text(f'LoadPlugin("{t.PLUGIN}")\n{text}\n')
    a = time.time()
    p = subprocess.Popen([t.HOST, "-v", "error", "-i", str(file), "-map", "0:v", "-f", "null", "-"], stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, errors="replace")
    full_speed(p)
    err = p.communicate(timeout=300)[1]
    if p.returncode or err.strip():
        raise RuntimeError(f"{name}: {err.strip()[:500]}")
    return time.time() - a


def compare(case):
    frames = 24
    name = f"pool_md5_{case}_{os.getpid()}"
    rc, want, err = t.avs(name, script(case, 1, 1, 0, frames))
    if rc or len(want) != frames:
        return f"reference failed: {err[:300]}"
    if len(set(want)) < 8:
        return "the test frames do not differ: proves nothing"
    for k, threads in CONFIGS[2:]:
        rc, got, err = t.avs(name, script(case, k, threads, 8, frames))
        if rc or got != want:
            return f"DIFFERENT with {k} graphs, {threads} threads: {err[:300]}"
    return "same"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--md5", action="store_true")
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--prefetch", type=int, default=14)
    ap.add_argument("--plugin")
    ap.add_argument("cases", nargs="*")
    a = ap.parse_args()
    if a.plugin:
        t.PLUGIN = os.path.abspath(a.plugin)
    cases = a.cases or list(CASES)
    if a.md5:
        cases = [c for c in cases if c not in NO_MD5]
        with cf.ThreadPoolExecutor(3) as ex:
            results = list(ex.map(compare, cases))
        for c, r in zip(cases, results):
            print(f"{c:12} {r}")
        return sum(r != "same" for r in results)
    cases = [c for c in cases if c not in ONLY_MD5]
    print(f"CPU load before: {load():.0%}; Prefetch({a.prefetch}); fps, best of {a.repeat}")
    print(f"{'graphs x threads':16}" + "".join(f"{f'{k}x' + (str(n) if n else 'auto'):>9}" for k, n in CONFIGS), flush=True)
    for case in cases:
        frames = CASES[case][1]
        base = min(seconds("pool", script(case, 1, 1, a.prefetch, frames, False)) for _ in range(a.repeat))
        print(f"{case:16}", end="", flush=True)
        for k, threads in CONFIGS:
            if case.startswith("scope") and (k, threads) in ((1, 1), (4, 4)):  # it takes no number of threads
                print(f"{'-':>9}", end="")
                continue
            s = min(seconds("pool", script(case, k, threads, a.prefetch, frames)) for _ in range(a.repeat))
            print(f"{frames / max(s - base, 1e-3):9.1f}", end="", flush=True)
        print(f"   (source {base:.2f} s)", flush=True)
    print(f"CPU load after: {load():.0%}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
