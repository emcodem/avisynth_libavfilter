"""Speed of samples/LavfiScope.avsi: python tests/scope_speed.py file [--old other.avsi] [--threads 0,4,8] [--repeat 1]
[--ffms2 dll] [--plugin dll] [--gpu true]. The file (UHD, with sound) is read by FFMS2; its first run makes the index. For an idle machine."""
import argparse, os, subprocess, time
import run_tests as t
import log_summary as trace
from prefetch import full_speed

ap = argparse.ArgumentParser()
ap.add_argument("file")
ap.add_argument("--old")
ap.add_argument("--threads", default="0,4,8")
ap.add_argument("--repeat", type=int, default=1)
ap.add_argument("--frames", type=int, default=300)
ap.add_argument("--gpu", default="true")
ap.add_argument("--ffms2", default=r"C:\dev\mvtools\release\mvtools_gpu_qtgmc_2026-12-24\plugins\ffms2.dll")
ap.add_argument("--plugin")
a = ap.parse_args()
if a.plugin:
    t.PLUGIN = os.path.abspath(a.plugin)
index = t.OUT / (os.path.basename(a.file) + ".ffindex")
SRC = f'''LoadPlugin("{os.path.abspath(a.ffms2)}")
f = "{os.path.abspath(a.file)}"
FFIndex(f, cachefile="{index}", indexmask=-1)
v = FFVideoSource(f, cachefile="{index}")
AudioDub(v, FFAudioSource(f, cachefile="{index}"))
Trim(0, {a.frames - 1})
'''


def seconds(name, text, log):
    f = t.OUT / f"{name}.avs"
    f.write_text(f'LoadPlugin("{t.PLUGIN}")\n{text}\n')
    log.unlink(missing_ok=True)
    b = time.time()
    p = subprocess.Popen([t.HOST, "-v", "error", "-i", str(f), "-map", "0:v", "-f", "null", "-"], stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, errors="replace",
                         env={**os.environ, "AVSLAVFI_LOG": str(log)})
    full_speed(p)
    err = p.communicate(timeout=300)[1]
    if p.returncode or err.strip():
        raise RuntimeError(err[:500])
    return time.time() - b


seconds("speed_index", SRC, t.OUT / "speed.log")
scripts = {"source": None, **({"old": a.old} if a.old else {}), "scope": str(t.ROOT / "samples/LavfiScope.avsi")}
for name, avsi in scripts.items():
    for threads in map(int, a.threads.split(",")):
        text = SRC if not avsi else f'Import("{os.path.abspath(avsi)}")\n{SRC}LavfiScope(type="nits", gpu={a.gpu}' + (")" if name == "old" else f", threads={threads})")
        text += f"\nPrefetch({threads})" if threads and name != "scope" else ""  # (the scope calls it itself)
        log = t.OUT / f"speed_{name}_{threads}.log"
        s = min(seconds(f"speed_{name}_{threads}", text, log) for _ in range(a.repeat))
        print(f"{name:7} Prefetch({threads}): {a.frames / s:6.1f} fps, start included", flush=True)
        if avsi:
            names, rows = trace.read(log)
            print("   " + trace.HEAD)
            for i in sorted(rows, key=int):  # in the order they are made in the script
                v = [r for r in rows[i] if r["kind"] == "V"]
                if v:
                    print(f"   {i}: {trace.line(trace.summary(v))}  {names[i][:60]}", flush=True)
