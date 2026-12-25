"""Time per jump when scrubbing: python tests/scrub.py   (1080p, far jumps in both directions; median of 3 runs)"""
import pathlib, subprocess, sys, time
ROOT = pathlib.Path(__file__).resolve().parent.parent
JUMPS = [1500, 200, 1100, 600, 1400, 50, 900, 300]
REPEAT = 6  # rounds over JUMPS for graphs that can start late

HEAD = f'LoadPlugin("{ROOT}/build/bin/avslavfi.dll")\nc = ColorBars(1920, 1080, "YV12").Trim(0, 1999).KillAudio()\n'

def run(graph, jumps):
    f = ROOT / "tests/out/scrub.avs"
    f.write_text(HEAD + f'c = c.Lavfi({graph})\n' + " + ".join(f"c.Trim({n}, -1)" for n in jumps))
    t = time.time()
    subprocess.run(["ffmpeg", "-v", "error", "-i", str(f), "-f", "null", "-"], check=True, timeout=100)
    return time.time() - t

for g in sys.argv[1:] or ['"null"', '"gblur=sigma=2"', '"yadif"', '"scale=1280:720,unsharp"', '"hqdn3d", preroll=10']:
    many = [j + r for r in range(REPEAT) for j in JUMPS]
    t = sorted((run(g, many) - run(g, JUMPS[:1])) / (len(many) - 1) * 1000 for _ in range(3))
    print(f"{g:36} {t[1]:6.0f} ms per jump   ({t[0]:.0f} .. {t[2]:.0f})", flush=True)
