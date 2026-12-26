"""What Prefetch gains, and where the time goes (PREFETCH.md). Speed only counts on an idle machine; restarts, extra
frames and the order of the requests are good on a busy one too.
The cases run one after the other on purpose: about a minute. For numbers to keep use --repeat 3.

  python tests/prefetch.py [--threads 0,8,24] [--repeat 1] [--md5] [case ...]

--md5: compare the pictures with those without Prefetch instead of measuring.
"""
import argparse, ctypes, os, subprocess, time
import run_tests as t
import log_summary as trace

FRAMES = 200
SRC = f'LavfiSource("testsrc2=s=1920x1080:r=25,format=yuv420p", frames=8).Loop({FRAMES // 8 + 1}).Trim(0,{FRAMES - 1})\n'
AVS = "Blur(1.5).Blur(1.5).Sharpen(1).Blur(1.5).Blur(1.5).Sharpen(1)"


def lavfi(graph, args="", log=True):
    return f'Lavfi("{graph}"{args}{", log=LOG" if log else ""})'


CASES = {
    "source": "",  # what the script can reach at best
    "copy": lavfi("null"),
    "single": lavfi("gblur=sigma=8", ",threads=1"),
    "single_mt": lavfi("gblur=sigma=8"),
    "chain4": "\n".join([lavfi("gblur=sigma=8", ",threads=1")] * 4),
    "chain4_mt": "\n".join([lavfi("gblur=sigma=8")] * 4),
    "chain4_temporal": "\n".join([lavfi("hqdn3d", ",threads=1")] * 4),
    "avs_only": f"{AVS}\n{AVS}",
    "between_avs": f"{AVS}\n{lavfi('gblur=sigma=8', ',threads=1')}\n{AVS}",
    "between_avs_temporal": f"{AVS}\n{lavfi('hqdn3d', ',threads=1')}\n{AVS}",
    "vulkan": lavfi("avgblur_vulkan=sizeX=15,hwdownload,format=yuv420p").replace("Lavfi(", "LavfiVk("),
}


def full_speed(process):
    """Windows 11 keeps a process without a window (ssh, services) on the E-cores at a low clock: not for our numbers."""
    class State(ctypes.Structure):
        _fields_ = [("version", ctypes.c_ulong), ("control", ctypes.c_ulong), ("state", ctypes.c_ulong)]
    s = State(1, 1, 0)  # EXECUTION_SPEED: under our control, not throttled
    if not ctypes.windll.kernel32.SetProcessInformation(ctypes.c_void_p(int(process._handle)), 4, ctypes.byref(s), ctypes.sizeof(s)):
        print("warning: the process may be throttled")


def cpu_seconds(process):
    a = [ctypes.c_ulonglong() for _ in range(4)]
    ctypes.windll.kernel32.GetProcessTimes(ctypes.c_void_p(int(process._handle)), *map(ctypes.byref, a))
    return (a[2].value + a[3].value) / 1e7


def load(seconds=1.0):
    """share of the CPU the whole machine uses"""
    def now():
        a = [ctypes.c_ulonglong() for _ in range(3)]
        ctypes.windll.kernel32.GetSystemTimes(*map(ctypes.byref, a))
        return [x.value for x in a]
    a = now(); time.sleep(seconds); b = now()
    return 1 - (b[0] - a[0]) / max(b[1] - a[1] + b[2] - a[2], 1)


def script(case, threads, log):
    return f'LOG="{log}"\n{SRC}{CASES[case]}' + (f"\nPrefetch({threads})" if threads else "")


def measure(case, threads):
    log = t.OUT / f"pf_{case}_{threads}.log"
    f = t.OUT / f"pf_{case}_{threads}.avs"
    f.write_text(f'LoadPlugin("{t.PLUGIN}")\n{script(case, threads, log)}\n')
    a = time.time()
    p = subprocess.Popen([t.HOST, "-v", "error", "-i", str(f), "-map", "0:v", "-f", "null", "-"], stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, errors="replace")
    full_speed(p)
    err = p.communicate(timeout=600)[1]
    s = time.time() - a
    if p.returncode or err.strip():
        raise RuntimeError(f"{case} {threads}: {err}")
    return s, cpu_seconds(p), trace.read(log)[1] if "log=" in CASES[case] else {}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--threads", default="0,8,24")
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--md5", action="store_true")
    ap.add_argument("--plugin")
    ap.add_argument("cases", nargs="*")
    a = ap.parse_args()
    if a.plugin:
        t.PLUGIN = os.path.abspath(a.plugin)
    threads = [int(x) for x in a.threads.split(",")]
    bad = 0
    name = f"pf_md5_{os.getpid()}"  # several runs at the same time must not share files
    print(f"CPU load before: {load():.0%}")
    for case in a.cases or CASES:
        print(f"\n{case}", flush=True)
        if a.md5:
            want = None
            for p in [0] + [x for x in threads if x]:
                rc, got, err = t.avs(name, script(case, p, t.OUT / f"{name}.log"))
                want = want or got
                ok = rc == 0 and len(got) == FRAMES and got == want
                bad += not ok
                print(f"  Prefetch({p}): {'same' if ok else 'DIFFERENT ' + err[:300]}", flush=True)
            continue
        print(f"  Prefetch     s  CPU s  cores  filter {trace.HEAD}")
        for p in threads:
            s, cpu, rows = min((measure(case, p) for _ in range(a.repeat)), key=lambda r: r[0])
            first = f"  {p or 'none':>8} {s:5.2f} {cpu:6.1f} {cpu / s:6.1f}"
            if not rows:
                print(first, flush=True)
            for i in sorted(rows, key=int):
                print(f"{first}  {i:>6} {trace.line(trace.summary(rows[i]))}", flush=True)
                first = " " * len(first)
    print(f"\nCPU load after: {load():.0%}")
    return bad


if __name__ == "__main__":
    raise SystemExit(main())
