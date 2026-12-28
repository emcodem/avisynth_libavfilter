"""Compares the plugin with ffmpeg.exe, frame by frame (MD5).

  python tests/run_tests.py [--host ffmpeg-with-avisynth] [name part ...]

The reference is the FFmpeg the plugin was built with (deps/ffmpeg-src/bin). The host that opens the .avs scripts is
another ffmpeg.exe, built with AviSynth support (default: the one in PATH).
"""
import argparse, concurrent.futures as cf, os, pathlib, re, subprocess, sys, time
import log_summary

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "tests" / "out"
REF = os.environ.get("REF_FFMPEG", str(ROOT / "deps/ffmpeg-src/bin/ffmpeg.exe"))
PLUGIN = ROOT / "build/bin/avslavfi.dll"
N = 60
HOST = "ffmpeg"


def run(cmd, env=None):
    p = subprocess.run(cmd, env={**os.environ, **(env or {})}, capture_output=True, text=True, errors="replace", timeout=60, stdin=subprocess.DEVNULL)
    return p.returncode, p.stdout, p.stderr


def md5s(text):
    return [l.split(",")[-1].strip() for l in text.splitlines() if l and l[0] != "#"]


def avs(name, script, env=None):
    f = OUT / f"{name}.avs"
    f.write_text(f'LoadPlugin("{PLUGIN}")\n{script}\n')
    rc, out, err = run([HOST, "-v", "error", "-i", str(f), "-map", "0:v", "-f", "framemd5", "-"], env)
    return rc, md5s(out), err


def src(fmt, pattern="testsrc2", n=N):
    return f'LavfiSource("{pattern}=s=320x240:r=25,format={fmt}", frames={n})'


def ref(name, fmt, graph, clips, out_fmt):
    """the graph in ffmpeg.exe, on files with the same frames as the clips"""
    cmd = [REF, "-v", "error"]
    for i, (pattern, n) in enumerate(clips):
        f = OUT / f"{name}_{i}.nut"
        rc, _, err = run([REF, "-v", "error", "-y", "-f", "lavfi", "-i", f"{pattern}=s=320x240:r=25,format={fmt}",
                          "-frames:v", str(n), "-c:v", "rawvideo", str(f)])
        if rc:
            raise RuntimeError(err)
        cmd += ["-i", str(f)]
    rc, out, err = run(cmd + ["-filter_complex", graph, "-pix_fmt", out_fmt, "-fps_mode", "passthrough", "-f", "framemd5", "-"])
    if rc:
        raise RuntimeError("reference: " + err)
    return md5s(out)


ONE = [("testsrc2", N)]
TWO = [("testsrc2", N), ("smptebars", N)]


def same(name, graph, fmt="yuv420p", clips=ONE, out=None, args="", post="", pick=None, tail=0):
    """tail: this many last frames may be missing in ffmpeg.exe's output (the plugin repeats the last one)"""
    want = ref(name, fmt, graph, clips, out or fmt)
    script = "".join(f"c{i}={src(fmt, *c)}\n" for i, c in enumerate(clips))
    script += f'Lavfi({", ".join(f"c{i}" for i in range(len(clips)))}, "{graph}"{args}){post}'
    rc, got, err = avs(name, script)
    if rc or not got:
        return f"host failed: {err.strip()}"
    if tail and 0 < len(got) - len(want) <= tail:
        want += [want[-1]] * (len(got) - len(want))
    if pick:
        want = pick(want)
    if got != want:
        d = next((i for i, (a, b) in enumerate(zip(got, want)) if a != b), None)
        return f"{len(got)} frames, expected {len(want)}; first difference: {d}"


def avs_pair(name, before, graph, ref_before):
    want = ref(name, "yuv420p", ref_before + graph, ONE, "yuv420p")
    rc, got, err = avs(name, f'{src("yuv420p")}{before}.Lavfi("{graph}")')
    return None if got == want else f"{len(got)} frames differ {err}"


def audio(name):
    res = []
    for i, f in enumerate(("", '.Lavfi("hflip")')):
        p = OUT / f"{name}{i}.avs"
        p.write_text(f'LoadPlugin("{PLUGIN}")\nColorBars(320, 240, "YV12").Trim(0, 30){f}\n')
        res.append(run([HOST, "-v", "error", "-i", str(p), "-map", "0:a", "-f", "md5", "-"])[1])
    return None if res[0] and res[0] == res[1] else str(res)


def source(name, graph, n, args=""):
    rc, out, err = run([REF, "-v", "error", "-f", "lavfi", "-i", graph, "-frames:v", str(n), "-f", "framemd5", "-"])
    rc2, got, err2 = avs(name, f'LavfiSource("{graph}"{args or f", frames={n}"})')
    return None if got and got == md5s(out) else f"{len(got)} frames; {err} {err2}"


def error(name, script, text, env=None):
    rc, got, err = avs(name, script, env)
    return None if text in err else f"expected '{text}', got: {err.strip() or 'no error'}"


def prop(name, script, expr, check):
    f = OUT / f"{name}.txt"
    f.unlink(missing_ok=True)
    rc, got, err = avs(name, f'{script}\nWriteFile("{f}", """{expr}""")')
    lines = f.read_text().split("\n") if f.exists() else []
    return None if lines and check([l for l in lines if l]) else f"{lines[:3]} {err}"


def log(name):
    """argument log=: every request is in it, with what the graph did"""
    p = OUT / f"{name}.log"
    p.unlink(missing_ok=True)
    rc, got, err = avs(name, f'{src("yuv420p")}.Lavfi("hqdn3d", log="{p}").Trim(0, 9).Reverse()')
    if rc or not p.exists():
        return f"no log: {err}"
    rows = log_summary.read(p)[1].get("1", [])
    made = sum(r["made"] for r in rows)
    return None if {r["n"] for r in rows} >= set(range(10)) and 9 <= made <= 11 else f"{len(rows)} requests, {made} made"


def threaded(name, script, threads=(4, 24), restarts=None, env=None):
    """the same frames with Prefetch as without; {pf} in the script: another Prefetch inside. restarts: allowed ones"""
    rc, want, err = avs(name, script.replace("{pf}", ""), env)
    if rc or not want:
        return err
    for t in threads:
        p = OUT / f"{name}_{t}.log"
        p.unlink(missing_ok=True)
        rc, got, err = avs(f"{name}_{t}", script.replace("{pf}", f".Prefetch({t})") + f"\nPrefetch({t})",
                           {**(env or {}), "AVSLAVFI_LOG": str(p)})
        if rc or got != want:
            d = next((i for i, (a, b) in enumerate(zip(got, want)) if a != b), None)
            return f"Prefetch({t}): {len(got)} frames, expected {len(want)}; first difference: {d} {err}"
        opens = sum(r["opens"] for rows in log_summary.read(p)[1].values() for r in rows if r["kind"] == "V")
        if restarts is not None and opens > restarts:
            return f"Prefetch({t}): {opens} restarts"


def log_env(name):
    p = OUT / f"{name}.log"
    p.unlink(missing_ok=True)
    avs(name, f'{src("yuv420p")}.Lavfi("hflip")', {"AVSLAVFI_LOG": str(p)})
    return None if p.exists() and len(log_summary.read(p)[0]) == 2 else "not two filters in the log"


def log_foreign(name):
    p = OUT / f"{name}.txt"
    p.write_text("precious")
    r = error(name, f'{src("yuv420p")}.Lavfi("hflip", log="{p}")', "not a log of this plugin")
    return r or (None if p.read_text() == "precious" else "the file was overwritten")


rev = lambda w: w[::-1]
shuffle = ".SelectEvery(10, 7, 2, 9, 0, 1)"
shuffled = lambda w: [w[b + o] for b in range(0, N, 10) for o in (7, 2, 9, 0, 1)]

CASES = {
    # formats
    **{f"fmt_{f}": (lambda n, f=f: same(n, "gblur=sigma=2", f)) for f in (
        "yuv420p", "yuv422p", "yuv444p", "gray", "yuv420p10le", "yuv422p10le", "yuv444p12le", "yuv420p16le",
        "gray16le", "gbrp", "gbrp10le", "gbrp16le", "yuva420p", "yuva444p10le")},
    **{f"packed_{f}": (lambda n, f=f: same(n, "hflip", f)) for f in ("bgr24", "bgra", "bgr48le", "bgra64le")},
    # hflip cannot do packed 4:2:2: the graph's own output is planar
    "packed_yuyv422": lambda n: same(n, "hflip", "yuyv422", out="yuv422p"),
    "packed_yuyv422_out": lambda n: same(n, "hflip,format=yuyv422", "yuyv422"),
    # one in, one out
    "hqdn3d": lambda n: same(n, "hqdn3d"),
    "eq": lambda n: same(n, "eq=contrast=1.3:saturation=1.5"),
    "chain": lambda n: same(n, "scale=200:100,unsharp,pad=220:120:10:10"),
    "convert": lambda n: same(n, "format=nv12", out="yuv420p"),
    "yadif_double": lambda n: same(n, "yadif=1", tail=1),
    "fps_up": lambda n: same(n, "fps=50"),
    "fps_down": lambda n: same(n, "fps=10"),
    "tblend": lambda n: same(n, "tblend=average", tail=1),
    "split_inside": lambda n: same(n, "split[a][b];[a]hflip[c];[b][c]hstack"),
    "timeline_expr": lambda n: same(n, "hue=h=t*90"),
    "minterpolate": lambda n: same(n, "minterpolate=fps=50:mi_mode=blend", tail=3),
    # several in
    "overlay": lambda n: same(n, "[0:v][1:v]overlay=10:20", clips=TWO),
    "overlay_plain": lambda n: same(n, "overlay=10:20", clips=TWO),
    "overlay_swapped": lambda n: same(n, "[1:v][0:v]overlay=10:20", clips=TWO),
    "hstack3": lambda n: same(n, "hstack=3", clips=TWO + [("rgbtestsrc", N)]),
    "same_input_twice": lambda n: same(n, "[0:v][0:v]vstack"),
    # length
    "concat_count": lambda n: same(n, "concat", clips=[("testsrc2", 20), ("smptebars", 30)], args=", count=true"),
    "select_count": lambda n: same(n, "select='not(mod(n\\,3))'", args=", count=true"),
    "trim_frames": lambda n: same(n, "trim=start_frame=5:end_frame=25", args=", frames=20"),
    # random access
    "reverse": lambda n: same(n, "hqdn3d", args=", preroll=-1", post=".Reverse()", pick=rev),
    # (with the usual cache: frames that a graph makes only to warm up must not be used)
    **{f"reverse_{g.split('=')[0]}": (lambda n, g=g: same(n, g, args=", preroll=5", post=".Reverse()", pick=lambda w: rev(w + w[-1:] * (N - len(w)))))
       for g in ("yadif", "bwdif=0", "tmix=frames=3", "atadenoise=s=5", "w3fdif=mode=frame", "tblend=average,yadif")},
    "reverse_small_cache": lambda n: same(n, "hqdn3d", args=", cache=1, preroll=-1", post=".Reverse()", pick=rev),
    "trim_after": lambda n: same(n, "hqdn3d", args=", preroll=-1", post=".Trim(41, 0)", pick=lambda w: w[41:]),
    # without preroll a jump is a graph that starts at the wanted frame: what a cut before the filter gives
    "trim_cold": lambda n: None if (g := avs(n, src("yuv420p") + '.Lavfi("hqdn3d").Trim(41, 0)'))[1] == avs(n + "w", src("yuv420p") + '.Trim(41, 0).Lavfi("hqdn3d")')[1] != [] else g[2] or "wrong pictures",
    "shuffle": lambda n: same(n, "hqdn3d", args=", cache=2, preroll=-1", post=shuffle, pick=shuffled),
    "shuffle_yadif": lambda n: same(n, "yadif", args=", cache=2, preroll=2", post=shuffle, pick=shuffled),
    "preroll_reverse": lambda n: same(n, "gblur", args=", cache=1, preroll=2", post=".Reverse()", pick=rev),
    "preroll_temporal": lambda n: same(n, "yadif", args=", cache=2, preroll=4", post=shuffle, pick=shuffled),
    "prefetch": lambda n: same(n, "hqdn3d", post=".TemporalSoften(2, 0, 0).Prefetch(4)"),
    # with Prefetch
    "pf_chain": lambda n: threaded(n, src("yuv420p") + '.Lavfi("hqdn3d").Lavfi("yadif").Lavfi("gblur")', restarts=0),
    "pf_small_cache": lambda n: threaded(n, src("yuv420p") + '.Lavfi("hqdn3d", cache=1)', restarts=0),
    "pf_rates": lambda n: threaded(n, src("yuv420p") + '.Lavfi("yadif=1").Lavfi("fps=10").Lavfi("fps=50")', restarts=0),
    "pf_select": lambda n: threaded(n, src("yuv420p") + """.Lavfi("select='not(mod(n,3))'", frames=20)""", restarts=0),
    "pf_past_end": lambda n: threaded(n, src("yuv420p") + '.Lavfi("trim=end_frame=20", frames=50)', restarts=0),
    "pf_sparse": lambda n: threaded(n, src("yuv420p") + '.Lavfi("hqdn3d").SelectEvery(3, 1)'),
    # skipped frames, two filters with a memory: no request in disorder may look like a jump
    **{f"pf_sparse_{k}": lambda n, k=k: threaded(n, src("yuv420p", n=300) + f'.Lavfi("hqdn3d").Lavfi("hqdn3d").SelectEvery({k}, 1)', restarts=0) for k in (4, 12)},
    "pf_shuffle": lambda n: threaded(n, src("yuv420p") + '.Lavfi("hqdn3d", cache=2, preroll=-1)' + shuffle),
    "pf_reverse": lambda n: threaded(n, src("yuv420p") + '.Lavfi("yadif", cache=2, preroll=2).Reverse()'),
    "pf_neighbours": lambda n: threaded(n, src("yuv420p") + '.Lavfi("hqdn3d").TemporalSoften(3, 10, 10).Lavfi("hqdn3d")'),
    "pf_inner": lambda n: threaded(n, src("yuv420p") + '.Lavfi("hqdn3d"){pf}.Lavfi("hqdn3d"){pf}.Lavfi("gblur")'),
    "pf_branches": lambda n: threaded(n, f'a={src("yuv420p")}.Lavfi("hqdn3d")\nLavfi(a, a.Lavfi("hflip"), a.Lavfi("gblur").Lavfi("hqdn3d"), "[0:v][1:v][2:v]hstack=3")'),
    "pf_outputs": lambda n: threaded(n, f'r={src("yuv420p")}.Lavfi("split[a][b];[a]hqdn3d[c];[b]hflip[d]")\nStackVertical(r[0], r[1])'),
    "pf_bgr": lambda n: threaded(n, src("bgra") + '.Lavfi("hflip").Lavfi("vflip")'),
    "pf_sound": lambda n: threaded(n, 'ColorBars(320, 240, "YV12").Trim(0, 60).Lavfi("volume=0.5").Lavfi("showwaves=s=320x100:r=30,format=yuv420p")'),
    # an error in the middle of a filter before: it arrives, nothing hangs
    "pf_error": lambda n: error(n, src("yuv420p") + """.Lavfi("scale=w='if(gte(t,1),160,320)':h=240:eval=frame").Lavfi("hqdn3d").Lavfi("gblur").Prefetch(8)""", "changed its frame size"),
    "log": log,
    "log_env": log_env,
    "log_foreign": log_foreign,
    # memory that FFmpeg cannot read in place
    "crop_unaligned": lambda n: avs_pair(n, '.Crop(6, 2, -10, -4, align=false)', "gblur=sigma=2", "crop=304:234:6:2,"),
    "audio_kept": lambda n: audio(n),
    # sources
    "source": lambda n: source(n, "testsrc2=s=320x240:r=30", 40),
    "source_count": lambda n: source(n, "mandelbrot=s=160x120,trim=end_frame=12,format=yuv420p", 12, ", count=true"),
    # frame properties
    "prop_metadata": lambda n: prop(n, src("yuv420p") + '.Lavfi("signalstats")', 'propGetString("lavfi_signalstats_YAVG")',
                                    lambda l: len(l) >= N and float(l[0]) > 0),
    "prop_kept": lambda n: prop(n, src("yuv420p") + '.ScriptClip("""propSet("mine", current_frame)""").Lavfi("yadif=1")',
                                'String(current_frame) + " " + String(propGetInt("mine"))',
                                lambda l: len(l) >= 2 * N and all(int(x.split()[0]) // 2 == int(x.split()[1]) for x in l)),
    "prop_field": lambda n: prop(n, src("yuv420p") + '.propSet("_FieldBased", 1).Lavfi("yadif")',
                                 'propGetInt("_FieldBased")', lambda l: set(l) == {"0"}),
    "prop_matrix": lambda n: prop(n, src("yuv420p") + '.propSet("_Matrix", 1).propSet("_ColorRange", 1).Lavfi("hflip")',
                                  'String(propGetInt("_Matrix")) + String(propGetInt("_ColorRange"))',
                                  lambda l: set(l) == {"11"}),
    # messages
    "err_option": lambda n: error(n, src("yuv420p") + '.Lavfi("gblur=nonsense=3")', "nonsense"),
    "err_filter": lambda n: error(n, src("yuv420p") + '.Lavfi("nosuchfilter")', "nosuchfilter"),
    "err_length": lambda n: error(n, src("yuv420p") + '.Lavfi("select=1")', "frames=N"),
    "err_inputs": lambda n: error(n, src("yuv420p") + '.Lavfi("overlay")', "more than there are clips"),
    "err_unused": lambda n: error(n, f'a={src("yuv420p")}\nLavfi(a, a, "hflip")', "does not use clip 1"),
    "err_no_audio": lambda n: error(n, src("yuv420p") + '.Lavfi("volume=2")', "clips with audio"),
    "err_no_audio_label": lambda n: error(n, src("yuv420p") + '.Lavfi("[0:a]volume=2")', "has no audio"),
    "err_atempo": lambda n: error(n, AV + 'Lavfi(c, "atempo=2")', "atempo"),
    "err_source": lambda n: error(n, 'LavfiSource("testsrc2")', "needs its length"),
    "err_float": lambda n: error(n, src("yuv420p") + '.ConvertBits(32).Lavfi("hflip")', "no counterpart"),
}


# ---- fields, compared with AviSynth's own filters
def clip_state(name, script):
    """the pictures, and per frame: number, field-based, parity"""
    f = OUT / f"{name}.txt"
    f.unlink(missing_ok=True)
    rc, got, err = avs(name, f'{script}\nglobal k = last\nWriteFile("{f}", """String(current_frame) + " " + '
                             'String(k.IsFieldBased()) + " " + String(k.GetParity(current_frame))""")')
    if rc or not got:
        raise RuntimeError(err)
    return got, set(f.read_text().split("\n")) - {""}


def like_avs(name, script, reference):
    (got, state), (want, want_state) = clip_state(name, script), clip_state(name + "_ref", reference)
    if got != want:
        d = next((i for i, (a, b) in enumerate(zip(got, want)) if a != b), None)
        return f"{len(got)} frames, expected {len(want)}; first difference: {d}"
    return None if state == want_state else f"frames that differ in state: {sorted(state ^ want_state)[:6]}"


def interlaced(order, prop):
    """25i, made of the fields of 50 moving pictures a second"""
    return src("yuv420p").replace("r=25", "r=50") + f".Assume{order}().SeparateFields().SelectEvery(4, 0, 3).Weave()" + prop


def deint(name, order, graph, prop, call="Lavfi", tail=""):
    """the field order arrives: same pictures as with the order given by hand, and not those of the other order"""
    clip = interlaced(order, prop)
    rc, got, err = avs(name, f'{clip}.{call}("{graph}=1{tail}")')
    (_, tff, e1), (_, bff, e2) = (avs(f"{name}_{o}", f'{clip}.{call}("{graph}=1:parity={o}{tail}")') for o in ("tff", "bff"))
    if not got or tff == bff:
        return f"nothing to compare: {err}{e1}{e2}"
    return None if got == (tff if order == "TFF" else bff) else "wrong field order" if got in (tff, bff) else "other pictures"


NO_PROP = '.propDelete("_FieldBased")'
FB = 'String(propGetInt("_FieldBased")) + String(GetParity(current_frame))'
for o in ("TFF", "BFF"):
    CASES.update({
        # LavfiSource sets _FieldBased=0, as most sources do
        **{f"field_separate_{o.lower()}{k}": (lambda n, c=src("yuv420p") + p + f".Assume{o}()": like_avs(
            n, c + '.Lavfi("separatefields")', c + ".SeparateFields()")) for k, p in (("", ""), ("_noprop", NO_PROP))},
        f"field_separate_weave_{o.lower()}": lambda n, c=interlaced(o, ""): like_avs(n, c + '.Lavfi("separatefields").Weave()', c),
        f"field_null_{o.lower()}": lambda n, c=interlaced(o, "") + ".SeparateFields()": like_avs(n, c + '.Lavfi("null")', c),
        **{f"field_{g}_{o.lower()}{k}": (lambda n, o=o, g=g, p=p: deint(n, o, g, p))
           for g in ("yadif", "bwdif") for k, p in (("_noprop", NO_PROP), ("_prop", f'.propSet("_FieldBased", {1 + (o == "TFF")})'))},
        f"field_vk_bwdif_{o.lower()}": lambda n, o=o: deint(n, o, "bwdif_vulkan", NO_PROP, "LavfiVk", ",hwdownload,format=yuv420p"),
    })
CASES.update({
    # FFmpeg's weave does not look at the frames: bottom field first only by its option
    **{f"field_{g}_{o.lower()}": (lambda n, c=interlaced(o, "") + ".SeparateFields()", g=g, a=a, w=w: like_avs(
        n, f'{c}.Lavfi("{g}{a}").Trim(0, 25)', f"{c}.{w}().Trim(0, 25)"))
       for g, w in (("weave", "Weave"), ("doubleweave", "DoubleWeave")) for o, a in (("TFF", ""), ("BFF", "=first_field=bottom"))},
    "field_setfield_bff": lambda n: prop(n, src("yuv420p") + '.AssumeTFF().Lavfi("setfield=bff")', FB, lambda l: set(l) == {"1false"}),
    "field_setfield_tff": lambda n: prop(n, src("yuv420p") + '.AssumeBFF().Lavfi("setfield=tff")', FB, lambda l: set(l) == {"2true"}),
    "field_setfield_next": lambda n: like_avs(n, src("yuv420p") + '.AssumeTFF().Lavfi("setfield=bff").SeparateFields()',
                                              src("yuv420p") + ".AssumeBFF().SeparateFields()"),
    "field_source": lambda n: prop(n, 'LavfiSource("testsrc2=s=320x240:r=25,format=yuv420p,setfield=tff", frames=20)', FB,
                                   lambda l: set(l) == {"2true"}),
    "field_source_separate": lambda n: like_avs(
        n, src("yuv420p").replace("yuv420p", "yuv420p,setfield=tff,separatefields").replace(f"frames={N}", f"frames={2 * N}"),
        src("yuv420p") + ".AssumeTFF().SeparateFields()"),
    # one output of single fields, one of frames
    **{f"field_outputs{i}": (lambda n, i=i, w=w: like_avs(
        n, f'{src("yuv420p")}.AssumeTFF()\nLavfi("split[a][b];[a]separatefields[c];[b]hflip[d]")[{i}]',
        src("yuv420p") + ".AssumeTFF()" + w)) for i, w in ((0, ".SeparateFields()"), (1, ".FlipHorizontal()"))},
    # the property says progressive: the parity does not make it interlaced
    "field_progressive": lambda n: like_avs(n, src("yuv422p") + '.AssumeTFF().Lavfi("fieldorder=bff")', src("yuv422p") + ".AssumeTFF()")
    or prop(n, src("yuv420p") + '.AssumeTFF().Lavfi("null")', FB, lambda l: set(l) == {"0true"}),
    "field_interlaced": lambda n: prop(n, src("yuv420p") + NO_PROP + '.AssumeTFF().Lavfi("null")', FB, lambda l: set(l) == {"2true"})
    or prop(n, src("yuv420p") + NO_PROP + '.AssumeBFF().Lavfi("null")', FB, lambda l: set(l) == {"1false"}),
    "field_no_parity": lambda n: prop(n, src("yuv420p") + NO_PROP + '.Lavfi("null")', FB, lambda l: set(l) == {"0false"}),
    "field_pf": lambda n: threaded(n, interlaced("BFF", NO_PROP) + '.Lavfi("separatefields").Weave().Lavfi("yadif=1")'),
})


# ---- audio. Test sound: 10 s, a sweep on the left, a tone with steps on the right
SOUND = "aevalsrc=exprs='0.5*sin(300*t*t)|0.4*sin(2000*t)*gt(mod(t\\,1)\\,0.5)':s=48000:c=stereo:d=10"
AV = (f'a = LavfiSource("{SOUND},aformat=sample_fmts=flt", duration=10)\n'
      'v = LavfiSource("testsrc2=s=320x240:r=25,format=yuv420p", frames=250)\nc = AudioDub(v, a)\n')
RATE = 48000


def raw(cmd, fmt):
    p = subprocess.run(cmd + ["-c:a", "pcm_" + fmt, "-f", fmt, "-"], capture_output=True, timeout=60, stdin=subprocess.DEVNULL)
    if p.returncode:
        raise RuntimeError(p.stderr.decode(errors="replace"))
    return p.stdout


def hear(name, script, fmt="f32le"):
    f = OUT / f"{name}.avs"
    f.write_text(f'LoadPlugin("{PLUGIN}")\n{script}\n')
    return raw([HOST, "-v", "error", "-i", str(f), "-map", "0:a"], fmt)


def compare(got, want):
    if got != want:
        d = next((i for i, (x, y) in enumerate(zip(got, want)) if x != y), min(len(got), len(want)))
        return f"{len(got)} bytes, expected {len(want)}; first difference at byte {d}"
    return None if got else "no samples"


def ref_audio(name, graph, fmt, inputs=1, src_fmt="flt"):
    codec = {"flt": "pcm_f32le", "s16": "pcm_s16le", "s32": "pcm_s32le", "u8": "pcm_u8"}[src_fmt]
    f = OUT / f"{name}.wav"
    rc, _, err = run([REF, "-v", "error", "-y", "-f", "lavfi", "-i", f"{SOUND},aformat=sample_fmts={src_fmt}", "-c:a", codec, str(f)])
    if rc:
        raise RuntimeError(err)
    return raw([REF, "-v", "error"] + ["-i", str(f)] * inputs + ["-filter_complex", graph], fmt)


def sound(name, graph, fmt="f32le", args="", convert="", src_fmt="flt", inputs=1, cut=None):
    want = ref_audio(name, graph, fmt, inputs, src_fmt)
    got = hear(name, f'{AV}c = c{convert}\nLavfi({", ".join(["c"] * inputs)}, "{graph}"{args})', fmt)
    if cut:  # the plugin keeps the clip's length
        want = want[:cut].ljust(cut, b"\0")
    return compare(got, want)


def sound_jumps(name, graph, args=", preroll=25"):
    """samples in any order are the ones of a run from the start"""
    full = hear(name + "_full", f'{AV}Lavfi(c, "{graph}", preroll=-1)')
    at = (200, 20, 150, 151, 3, 240, 100, 0)
    got = hear(name, f'{AV}c = Lavfi(c, "{graph}"{args})\n' + " + ".join(f"c.Trim({n}, -2)" for n in at))
    step = len(full) // 250
    return compare(got, b"".join(full[n * step:(n + 2) * step] for n in at))


def outputs(name):
    """several outputs: an array of clips, picture and sound paired"""
    e = f'{AV}r = Lavfi(c, "[0:v]split[v0][v1];[0:a]asplit[a0][a1];[v0]hflip[x];[v1]vflip[y];[a0]volume=0.5[p];[a1]volume=0.25[q]"'
    e = e.replace('"[0:v]', '"[0:v]') + ")\n"
    res = []
    for i, (vf, vol) in enumerate((("hflip", 0.5), ("vflip", 0.25))):
        _, got, err = avs(f"{name}{i}", f"{e}r[{i}]")
        _, want, _ = avs(f"{name}{i}w", f'{AV}Lavfi(c, "{vf}")')
        res.append(None if got and got == want else f"picture {i}: {err}")
        res.append(compare(hear(f"{name}{i}", f"{e}r[{i}]"), hear(f"{name}{i}w", f'{AV}Lavfi(c, "volume={vol}")')))
    return "; ".join(r for r in res if r) or None


def pictures(name, graph, ref_graph, args="", n=None):
    f = OUT / f"{name}.wav"
    run([REF, "-v", "error", "-y", "-f", "lavfi", "-i", f"{SOUND},aformat=sample_fmts=flt", "-c:a", "pcm_f32le", str(f)])
    rc, out, err = run([REF, "-v", "error", "-i", str(f), "-filter_complex", ref_graph, "-an", "-pix_fmt", "yuv420p", "-f", "framemd5", "-"])
    _, got, err2 = avs(name, f'{AV}Lavfi(c, "{graph}"{args})')
    want = md5s(out)
    return None if got and got == want[:len(got)] and 0 <= len(want) - len(got) <= 3 else f"{len(got)}/{len(want)} frames {err}{err2}"


CASES.update({
    "a_volume": lambda n: sound(n, "volume=0.5"),
    "a_highpass": lambda n: sound(n, "highpass=f=200"),
    "a_chain": lambda n: sound(n, "equalizer=f=1000:g=6:w=1,acompressor,alimiter"),
    "a_loudnorm": lambda n: sound(n, "loudnorm=I=-23,aresample=48000", cut=RATE * 80),
    "a_resample": lambda n: sound(n, "aresample=44100", cut=44100 * 80),
    "a_pan_mono": lambda n: sound(n, "pan=mono|c0=0.5*c0+0.5*c1"),
    "a_pan_51": lambda n: sound(n, "pan=5.1|FL=FL|FR=FR|FC=0.5*FL|LFE=0.1*FR|BL=FL|BR=FR"),
    "a_atempo": lambda n: sound(n, "atempo=2", args=", count=true"),
    "a_atrim": lambda n: sound(n, "atrim=start=1:end=3", args=", duration=2"),
    "a_amix": lambda n: sound(n, "[0:a][1:a]amix", inputs=2),
    "a_same_twice": lambda n: sound(n, "[0:a][0:a]amerge,pan=stereo|c0=c0|c1=c3"),
    "a_24bit": lambda n: compare(hear(n, f'{AV}c.ConvertAudioTo24bit().Lavfi("anull")', "s32le"),
                                 hear(n + "w", f"{AV}c.ConvertAudioTo24bit().ConvertAudioTo32bit()", "s32le")),
    "a_16bit": lambda n: compare(hear(n, f'{AV}c.ConvertAudioTo16bit().Lavfi("channelmap=1|0")', "s16le"),
                                 hear(n + "w", f"{AV}c.ConvertAudioTo16bit().GetChannel(2, 1)", "s16le")),
    "a_8bit": lambda n: compare(hear(n, f'{AV}c.ConvertAudioTo8bit().Lavfi("anull")', "u8"),
                                hear(n + "w", f"{AV}c.ConvertAudioTo8bit()", "u8")),
    "a_mask": lambda n: prop(n, AV + 'c = Lavfi(c, "pan=5.1|FL=FL|FR=FR|FC=FL|LFE=FR|BL=FL|BR=FR")\nc', 'String(IsChannelMaskKnown()) + String(GetChannelMask())',
                             lambda l: set(l) == {"true63"}),
    "a_jump_late": lambda n: sound_jumps(n, "volume=0.5,pan=stereo|c0=c1|c1=c0"),
    "a_jump_eval": lambda n: sound_jumps(n, "volume=volume='abs(sin(t))':eval=frame"),
    "a_jump_exact": lambda n: sound_jumps(n, "highpass=f=200", ", preroll=-1"),
    "a_video_kept": lambda n: None if avs(n, AV + 'Lavfi(c, "volume=2")')[1] == avs(n + "w", AV + "c")[1] != [] else "picture changed",
    "a_source": lambda n: compare(hear(n, 'LavfiSource("sine=f=440:r=48000", duration=3)', "s16le"),
                                  raw([REF, "-v", "error", "-f", "lavfi", "-i", "sine=f=440:r=48000:d=3"], "s16le")),
    "av_showwaves": lambda n: pictures(n, "showwaves=s=320x240:r=25,format=yuv420p", "[0:a]showwaves=s=320x240:r=25,format=yuv420p"),
    "av_both": lambda n: (lambda s: compare(hear(n, s), hear(n + "w", AV + 'Lavfi(c, "volume=0.5")')) or
                          (None if avs(n, s)[1] == avs(n + "w", AV + 'Lavfi(c, "hqdn3d")')[1] != [] else "picture"))(
        AV + 'Lavfi(c, "[0:v]hqdn3d[v];[0:a]volume=0.5[a]")'),
    "av_outputs": outputs,
    "av_source": lambda n: (lambda s: None if len(avs(n, s)[1]) == 50 and len(hear(n, s, "s16le")) == 2 * RATE * 2 else "length")(
        'LavfiSource("testsrc2=s=320x240:r=25[v];sine=r=48000[a]", frames=50)'),
    "err_frames_audio": lambda n: error(n, 'LavfiSource("sine", frames=50)', "duration=seconds"),
})


# Far jumps (graphs that start late, with as much preroll as the filter looks back) against a run that always starts at 0.
JUMPS = (55, 3, 40, 17, 59, 28, 1, 47, 33, 10)
ARGS = {  # filters that need options, or do nothing without
    "alphaextract": ("yuva420p", ""), "boxblur": "2", "colorbalance": "rs=.3", "colorchannelmixer": ".5:.5",
    "colorcontrast": "rc=.5:rcw=1", "colorcorrect": "rl=.2", "colorlevels": "rimax=.8", "chromashift": "cbh=3",
    "colormatrix": "bt601:bt709", "colorspace": "all=bt709:iall=bt601-6-625", "convolution": "0 -1 0 -1 5 -1 0 -1 0",
    "colortemperature": "4000", "crop": "200:100:t*20:10", "curves": "vintage", "delogo": "20:20:40:40",
    "drawbox": "t*50:10:50:50:red", "eq": "brightness=.1*sin(t):eval=frame", "exposure": "1", "extractplanes": "y",
    "fieldorder": "tff", "fillborders": "5:5:5:5", "format": "yuv444p", "geq": "lum='lum(X,Y)*sin(T)'",
    "hqx": "2", "xbr": "2", "hue": "h=90*t", "il": "l=d", "lenscorrection": "k1=.2", "limiter": "50:200",
    "lut": "c0=negval", "lutrgb": "r=negval", "lutyuv": "y=negval", "nlmeans": "s=3:p=3:r=5", "noformat": "yuv420p",
    "pad": "400:300", "removegrain": "4", "rotate": "t", "scale": "200:100", "setdar": "1", "setfield": "tff",
    "setparams": "range=pc", "setrange": "pc", "setsar": "2", "shear": "shx=.2", "shuffleplanes": "0:2:1",
    "smartblur": "2", "split": "[a][b];[a][b]hstack", "transpose": "1", "vibrance": "1", "zscale": "200:100",
    "yadif": "1", "bwdif": "1", "tblend": "average", "tmix": "5", "fps": "50", "atadenoise": "s=7",
    "dctdnoiz": "10", "sab": "2",
}
TWO_IN = {"overlay": "[1:v]scale=100:80[s];[0:v][s]overlay=t*40:20", "blend": "blend=average", "hstack": "hstack",
          "vstack": "vstack", "xstack": "xstack=layout=0_0|w0_0", "alphamerge": "alphamerge"}


SPATIAL = """
    alphaextract avgblur bilateral boxblur cas chromahold chromakey chromanr chromashift colorbalance
    colorchannelmixer colorcontrast colorcorrect colorhold colorize colorkey colorlevels colormatrix colorspace
    colortemperature convolution crop curves dctdnoiz deband deflate delogo despill dilation drawbox drawgrid
    edgedetect epx eq erosion exposure extractplanes fieldorder fillborders format gblur geq gradfun grayworld
    greyedge hflip hqx hsvhold hsvkey hue il inflate kirsch lenscorrection limiter lumakey lut lutrgb lutyuv
    median monochrome negate nlmeans noformat null pad pixelize prewitt removegrain roberts rotate sab scale
    scharr setdar setfield setparams setrange setsar shear shuffleplanes smartblur sobel split swapuv tonemap
    transpose unsharp vflip vibrance xbr zscale avgblur_vulkan chromaber_vulkan flip_vulkan gblur_vulkan
    hflip_vulkan hwdownload hwupload nlmeans_vulkan scale_vulkan transpose_vulkan v360_vulkan vflip_vulkan
    aformat amerge anull asplit channelmap channelsplit dcshift join pan volume
""".split()
BACK = {"yadif": 2, "bwdif": 2, "bwdif_vulkan": 2, "overlay_vulkan": 1, "blend_vulkan": 1, "w3fdif": 2, "tblend": 1, "tmix": 5, "fps": 2,
        "atadenoise": 7, "overlay": 1, "blend": 1, "hstack": 1, "vstack": 1, "xstack": 1, "maskedmerge": 1, "alphamerge": 1}


def jumps(name, graph, fmt="yuv420p", clips=1, args="", rate=10, full_args="", fn="Lavfi"):
    """late starts give what a run from the start gives"""
    s = f"a = {src(fmt)}\nb = {src(fmt, 'mandelbrot').replace('r=25', f'r={rate}')}\n"
    c = "a, b" if clips == 2 else "a, a, b" if clips == 3 else "a"
    rc, full, err = avs(name + "_full", f'{s}{fn}({c}, "{graph}", preroll=-1{full_args})')
    fpos = [j * (len(full) // N) for j in JUMPS]
    pick = " + ".join(f"c.Trim({j}, {-2 if j + 1 < len(full) else -1})" for j in fpos)
    rc2, got, err2 = avs(name, f'{s}c = {fn}({c}, "{graph}", cache=1{args})\n{pick}')
    want = [m for j in fpos for m in full[j:j + 2]]
    if not full or got != want:
        bad = [i // 2 for i, (x, y) in enumerate(zip(got, want)) if x != y]
        return f"{len(got)}/{len(want)} frames, jumps {[fpos[i] for i in bad if i < len(fpos)]} {err}{err2}"


def short(name, graph, fn="Lavfi"):
    """jumps behind the end of a shorter second clip"""
    s = f"a = {src('yuv420p')}\nb = {src('yuv420p', 'mandelbrot', 20)}\n"
    _, full, err = avs(name + "_full", f'{s}{fn}(a, b, "{graph}", preroll=-1)')
    _, got, err2 = avs(name, f'{s}c = {fn}(a, b, "{graph}", cache=1)\nc.Trim(50, -3) + c.Trim(21, -3) + c.Trim(5, -3)')
    return None if len(full) == N and got == full[50:53] + full[21:24] + full[5:8] else f"{len(full)} {got == full} {err}{err2}"


AUDIO = {"aformat": "sample_fmts=dblp", "amerge": None, "anull": "", "asplit": "[a][b];[a][b]amix", "dcshift": "0.1",
         "channelmap": "1|0", "channelsplit": "[a][b];[b][a]join=inputs=2", "join": None, "pan": "stereo|c0=c1|c1=c0",
         "volume": "0.5"}



VK_ARGS = {"scale_vulkan": "=200:100", "transpose_vulkan": "=1", "chromaber_vulkan": "=dist_x=2:dist_y=1", "bwdif_vulkan": "=1",
           "gblur_vulkan": "=3", "v360_vulkan": "=e:flat", "nlmeans_vulkan": "=s=3:p=3:r=5",
           "overlay_vulkan": "=x=20:y=20", "blend_vulkan": "=all_mode=average"}
VK_DOWN = ",hwdownload,format=yuv420p"


def entry(f):
    pre = f", preroll={BACK.get(f, 0)}"
    if f in ("hwupload", "hwdownload"):
        return lambda n: jumps(n, "hwupload" + VK_DOWN, args=pre)
    if f.endswith("_vulkan"):
        return lambda n: jumps(n, f + VK_ARGS.get(f, "") + VK_DOWN, fn="LavfiVk", clips=2 if f in ("overlay_vulkan", "blend_vulkan") else 1, args=pre)
    if f in AUDIO:
        a = AUDIO[f]
        g = f"[0:a][0:a]{f},pan=stereo|c0=c0|c1=c3" if a is None else f + ("=" if a and a[0] != "[" else "") + a
        return lambda n: sound_jumps(n, g, "")
    a = ARGS.get(f, "")
    fmt, a = a if isinstance(a, tuple) else ("yuv420p", a)
    if f == "maskedmerge":
        return lambda n: jumps(n, f, clips=3, rate=25, args=pre)
    if f in TWO_IN:
        return lambda n: jumps(n, TWO_IN[f], clips=2, rate=25 if "stack" in f else 10, args=pre)
    return lambda n: jumps(n, f + ("" if not a or a[0] == "[" else "=") + a, fmt, args=pre)


CASES.update({f"back_{f}": entry(f) for f in SPATIAL + list(BACK)})


def late_sound(name, graph, late, lengths=(90,), bits="", args=""):
    """far jumps in long sound give the samples of a run from the start; late: whether graphs start late"""
    s = "".join(f'c{i} = LavfiSource("anoisesrc=r=48000:a=0.5:seed={i + 1}:d={d}[a];anoisesrc=r=48000:a=0.4:seed={i + 11}:d={d}[b];'
                f'[a][b]amerge,aformat=sample_fmts=flt", duration={d}){bits}\n' for i, d in enumerate(lengths))
    log = OUT / f"{name}.csv"
    log.unlink(missing_ok=True)
    clips = ", ".join(f"c{i}" for i in range(len(lengths)))
    fmt, size = ("s16le", 2) if bits else ("f32le", 4)
    want = hear(name + "_full", f'{s}Lavfi({clips}, "{graph}", duration={lengths[0]}, preroll=-1)', fmt)
    # (blocks of the graph have 1024 samples: places at their edges and inside; back, ahead, near, beyond the ends)
    at = [x for x in (70 * 48000 + 5, 2 * 48000, 1024 * 1500 - 1, 1024 * 3000, 61 * 48000 + 77, 20 * 48000, 0, 34 * 48000 + 1, 45 * 48000 - 300,
                      1024 * 4000 + 1023, 39 * 48000 + 11, 89 * 48000)]
    got = hear(name, f'{s}c = Lavfi({clips}, "{graph}", duration={lengths[0]}, log="{log}"{args})\n' + " ++ ".join(f"c.AudioTrim({x / 48000!r}, {(x + 3000) / 48000!r})" for x in at), fmt)
    frame = 2 * size
    parts = [want[x * frame:(x + 3000) * frame] for x in at]
    if len(want) != lengths[0] * 48000 * frame or not any(parts[1]):
        return f"bad reference, {len(want)} bytes"
    if got != b"".join(parts):
        n = 3000 * frame
        return f"{len(got)} bytes, wrong at {[x / 48000 for i, x in enumerate(at) if got[i * n:(i + 1) * n] != parts[i]]} s"
    if ("before the wanted place" in log.read_text()) != late:
        return "starts late" if not late else "never starts late"


EQUAL, SHORT2 = (90, 90), (90, 40)
JOINED = ",pan=stereo|c0=c0|c1=c3"
CASES.update({f"lates_{k}": lambda n, a=a: late_sound(n, *a) for k, a in {
    # every sample by itself: exact without preroll
    "volume": ("volume=0.5", True), "s16": ("volume=0.5,channelmap=1|0", True, (90,), ".ConvertAudioTo16bit()"),
    "formats": ("aformat=sample_fmts=s16,aresample=48000,volume=0.7,aformat=sample_fmts=dblp", True),
    "eval": ("volume='abs(sin(t))':eval=frame", True), "enable": ("volume=0.2:enable='between(t,30,61.5)'", True),
    "split": ("asplit[a][b];[a]volume=0.3[c];[c][b]join=inputs=2" + JOINED, True),
    "amerge": ("amerge" + JOINED, True, EQUAL), "join": ("join=inputs=2" + JOINED, True, EQUAL), "amix": ("amix", True, EQUAL),
    # the second clip has ended: nothing of its end is mixed in at the wrong place
    "amerge_short": ("amerge" + JOINED, True, SHORT2), "join_short": ("join=inputs=2" + JOINED, True, SHORT2),
    "amix_short": ("amix=normalize=0", True, SHORT2),
    # exact on demand
    "highpass": ("highpass=f=200", False, (90,), "", ", preroll=-1"), "resample": ("aresample=44100,aresample=48000", False, (90,), "", ", preroll=-1"),
    # sound made in the graph has no place in time of its own
    "source": ("anoisesrc=r=48000:a=0.1:seed=5,aformat=channel_layouts=stereo[s];[0:a][s]amix=duration=first", False),
    "atempo": ("atempo=2", False), "delay": ("adelay=1000:all=1", False),
}.items()})
CASES.update({
    # starting late would be wrong here: has to run from the start
    "late_frame_number": lambda n: jumps(n, "hue=h=n*3", args=", preroll=-1"),
    "late_enable_n": lambda n: jumps(n, "hflip=enable='gt(n,20)'", args=", preroll=-1"),
    "late_unknown": lambda n: jumps(n, "hqdn3d,gblur", args=", preroll=-1"),
    "late_setpts": lambda n: jumps(n, "setpts=PTS-STARTPTS,gblur", args=", preroll=2"),
    "late_trim": lambda n: same(
        n, "trim=start_frame=5", args=", frames=55, cache=1, preroll=2", post=".Reverse()", pick=rev),
    "late_mixed_rates": lambda n: jumps(n, "hstack", clips=2, args=", frames=60, preroll=2", full_args=", frames=60"),
    "late_inner_rate": lambda n: jumps(n, "[0:v]fps=10[x];[1:v][x]hstack", clips=2, rate=25, args=", preroll=2"),
    "late_tblend_chain": lambda n: jumps(n, "tblend=average,yadif=1", args=", preroll=4"),
    # these change the timing: they start at 0 whatever preroll says
    **{f"late_timing_{g.split('=')[0]}": lambda n, g=g: jumps(n, g, args=", frames=50", full_args=", frames=50")
       for g in ("random=frames=20:seed=3", "dejudder", "zoompan=z=1.1:d=1:s=320x240", "setpts=PTS+100", "select='mod(n,2)'")},
    "late_short_overlay": lambda n: short(n, "overlay=20:20"),
    "late_short_blend": lambda n: short(n, "blend=average"),
    "late_short_overlay_vulkan": lambda n: short(n, "overlay_vulkan=x=20:y=20" + VK_DOWN, "LavfiVk"),
    "late_short_blend_vulkan": lambda n: short(n, "blend_vulkan=all_mode=average" + VK_DOWN, "LavfiVk"),
    "err_vk_matrix": lambda n: error(n, f"LavfiVk({src('yuv420p')}, {src('yuv420p', 'smptebars')}, \"overlay_vulkan{VK_DOWN}\")", "_ColorRange"),
    "late_chain": lambda n: jumps(n, "yadif=1,tmix=4,scale=200:100,fps=25", args=", preroll=8"),
})


# ---- Vulkan. The token frames need mvtools plugins with the public GPU interface (MVTOOLS_DIR).
# Folders of this PC: environment variables, or lines NAME=value in tests/local.txt (not in git).
LOCAL = pathlib.Path(__file__).parent / "local.txt"
for line in LOCAL.read_text(encoding="utf-8").splitlines() if LOCAL.exists() else ():
    if "=" in line:
        os.environ.setdefault(*(x.strip() for x in line.split("=", 1)))
MVT = pathlib.Path(os.environ.get("MVTOOLS_DIR", "no-mvtools"))
OLD_MVT = pathlib.Path(os.environ.get("OLD_MVTOOLS_DIR", "no-old-mvtools"))  # a release without that interface


def load_mvtools(folder):
    return f'LoadPlugin("{folder}\\mvtools2.dll")\nLoadPlugin("{folder}\\cudafilters.dll")\n'


def public_api(folder):
    f = folder / "mvtools_gpu.dll"
    return f.exists() and b"mvgpu_get_api" in f.read_bytes()


MV = load_mvtools(MVT)


def vk_ref(name, graph, fmt, out, clips=1):
    cmd = [REF, "-v", "error", "-init_hw_device", "vulkan=vk", "-filter_hw_device", "vk"]
    for p in ("testsrc2", "mandelbrot")[:clips]:
        cmd += ["-f", "lavfi", "-i", f"{p}=s=320x240:r=25,format={fmt}"]
    up = "".join(f"[{i}:v]hwupload[u{i}];" for i in range(clips)) + "".join(f"[u{i}]" for i in range(clips))
    rc, text, err = run(cmd + ["-filter_complex", f"{up}{graph},hwdownload,format={out}", "-frames:v", str(N), "-fps_mode",
                               "passthrough", "-f", "framemd5", "-"])
    if rc:
        raise RuntimeError("reference: " + err)
    return md5s(text)


def vk_like(name, script, reference):
    """token frames against a script of the CPU"""
    _, want, err = avs(name + "_ref", reference)
    rc, got, err2 = avs(name, MV + script)
    return None if want and got == want else f"{len(got)} frames, expected {len(want)}: {err.strip()} {err2.strip()}"


def alpha(fmt):  # a picture in the alpha plane too
    return (f'LavfiSource("testsrc2=s=320x240:r=25,format=gbrp,split[a][b];[b]negate,format=gray[m];[a][m]alphamerge,format={fmt}", '
            f'frames={N})')


def vk(name, graph, call, fmt="yuv420p", out=None, clips=1, env=None, pick=None):
    """call: AviSynth expression with the clips a, b and the graph as {g}"""
    want = vk_ref(name, graph, fmt, out or fmt, clips)
    want = pick(want) if pick else want
    rc, got, err = avs(name, f"{MV}a = {src(fmt)}\nb = {src(fmt, 'mandelbrot')}\n" + call.replace("{g}", graph), env)
    if got != want or not got:
        d = next((i for i, (x, y) in enumerate(zip(got, want)) if x != y), None)
        return f"{len(got)} frames, expected {len(want)}; first difference: {d} {err.strip()}"


BLUR = "hflip_vulkan,avgblur_vulkan"  # (not gblur_vulkan: FFmpeg itself gives a wrong picture now and then)
TOK = 'a.CudaUpload().LavfiVk("{g}").CudaDownload()'
CASES.update({f"vk_fmt_{f}": (lambda f: lambda n: vk(n, "hflip_vulkan", TOK, f))(f) for f in (
    "yuv420p", "yuv422p", "yuv444p", "yuv420p10le", "yuv422p10le", "yuv444p10le", "yuv420p12le", "yuv420p16le", "yuv444p16le", "gray",
    "gray10le", "gray16le", "grayf32le", "gbrp", "gbrp10le", "gbrp12le", "gbrp14le", "gbrp16le", "gbrpf32le")})
CASES.update({f"vk_fmt_{f}": (lambda f: lambda n: vk_like(n, alpha(f) + '.CudaUpload().LavfiVk("hflip_vulkan").CudaDownload()',
                                                         alpha(f) + '.Lavfi("hflip")'))(f) for f in (
    "gbrap", "gbrap16le", "gbrapf32le", "yuva420p", "yuva422p10le", "yuva444p16le")})
CASES.update({
    "vk_normal_in": lambda n: vk(n, BLUR, 'a.LavfiVk("{g}").CudaDownload()'),
    "vk_normal_out": lambda n: vk(n, BLUR, 'a.CudaUpload().LavfiVk("{g},hwdownload,format=yuv420p")'),
    # one way only: a wrong order of the planes would cancel out on the way back
    "vk_rgb_in": lambda n: vk(n, "hflip_vulkan", 'a.LavfiVk("{g}").CudaDownload()', "gbrp"),
    "vk_rgb_out": lambda n: vk(n, "hflip_vulkan", 'a.CudaUpload().LavfiVk("{g},hwdownload,format=gbrp")', "gbrp"),
    "vk_alpha_in": lambda n: vk_like(n, alpha("gbrap") + '.LavfiVk("hflip_vulkan").CudaDownload()', alpha("gbrap") + '.Lavfi("hflip")'),
    "vk_alpha_out": lambda n: vk_like(n, alpha("gbrap") + '.CudaUpload().LavfiVk("hflip_vulkan,hwdownload,format=gbrap")', alpha("gbrap") + '.Lavfi("hflip")'),
    "vk_in_lavfi": lambda n: vk(n, BLUR, 'a.Lavfi("hwupload,{g},hwdownload,format=yuv420p")'),
    "vk_chain": lambda n: vk(n, "hflip_vulkan,avgblur_vulkan,vflip_vulkan",
                             'a.LavfiVk("hflip_vulkan").LavfiVk("avgblur_vulkan").LavfiVk("vflip_vulkan").CudaDownload()'),
    "vk_overlay": lambda n: vk(n, "overlay_vulkan=x=40:y=20", 'LavfiVk(a.CudaUpload(), b, "{g}").CudaDownload()', clips=2),
    "vk_scale": lambda n: vk(n, "scale_vulkan=w=200:h=120", TOK),
    "vk_scale_odd": lambda n: vk(n, "scale_vulkan=w=202:h=122", TOK),
    "vk_bwdif": lambda n: vk(n, "bwdif_vulkan=1", 'a.CudaUpload().LavfiVk("{g}").CudaDownload().Trim(0, -60)'),
    "vk_convert": lambda n: vk(n, "libplacebo=format=yuv444p", TOK, "yuv420p", "yuv444p"),
    "vk_reverse": lambda n: vk(n, BLUR, TOK + ".Reverse()", pick=lambda w: w[::-1]),
    # pictures dropped by mvtools and made again, on both sides
    "vk_evicted": lambda n: vk(n, BLUR, 'v = a.CudaUpload().LavfiVk("{g}")\n(v + v.Reverse() + v).LavfiVk("null").CudaDownload()',
                               env={"MVCUDA_CACHE_MB": "1"}, pick=lambda w: w + w[::-1] + w),
    "vk_evicted_rgb": lambda n: vk(n, "hflip_vulkan", 'v = a.CudaUpload().LavfiVk("{g}")\n(v + v.Reverse() + v).LavfiVk("null").CudaDownload()',
                                   "gbrp", env={"MVCUDA_CACHE_MB": "1"}, pick=lambda w: w + w[::-1] + w),
    # The number of the script environment: ours and mvtools' is the same, whoever is loaded first. A lost frame of another
    # environment (here: another number) is not made again.
    "vk_environment": lambda n: prop(n, 'x = mvtools_environment\n' + MV + src("yuv420p") + '.propSet("same", x == mvtools_environment ? 1 : 0)',
                                     'String(propGetInt("same"))', lambda l: set(l) == {"1"}),
    "err_vk_environment": lambda n: error(n, MV + src("yuv420p") + '.CudaUpload().LavfiVk("hflip_vulkan")\nv = last\nglobal mvtools_environment = "other"\n'
                                          '(v + v.Reverse() + v).LavfiVk("null").CudaDownload()', "of another script", {"MVCUDA_CACHE_MB": "1"}),
    # the luma of token frames that have the chroma too
    "vk_luma": lambda n: vk_like(n, src("yuv420p") + '.CudaUpload().ConvertToY8().LavfiVk("hflip_vulkan").CudaDownload()',
                                 src("yuv420p") + '.ConvertToY8().Lavfi("hflip")'),
    # without mvtools first, then with it, in one process
    "vk_late_mvtools": lambda n: None if (g := avs(n, f'a = {src("yuv420p")}\ntry {{ a.LavfiVk("hflip_vulkan")\nx = "no error" }} catch (e) {{ x = e }}\n'
                                                      f'Assert(FindStr(x, "was not found") > 0, x)\n{MV}a.LavfiVk("hflip_vulkan").CudaDownload()'))[1]
                       == ref(n, "yuv420p", "hflip", ONE, "yuv420p") else g[2] or "wrong pictures",
    "pf_vk": lambda n: threaded(n, MV + src("yuv420p") + '.CudaUpload().LavfiVk("avgblur_vulkan").LavfiVk("hflip_vulkan").CudaDownload()', restarts=0),
    "pf_vk_evicted": lambda n: threaded(n, MV + f'a={src("yuv420p")}\nv = a.CudaUpload().LavfiVk("avgblur_vulkan")\n(v + v.Reverse() + v).LavfiVk("null").CudaDownload()',
                                        env={"MVCUDA_CACHE_MB": "1"}),
    "vk_source": lambda n: None if (g := avs(n, MV + 'LavfiVkSource("color_vulkan=c=red:s=320x240:r=25,libplacebo=format=yuv420p", frames=9).CudaDownload()'))[1]
                 and len(g[1]) == 9 and len(set(g[1])) == 1 else g[2],
    "vk_props": lambda n: prop(n, MV + src("yuv420p") + '.propSet("_Matrix", 1).propSet("mine", 7).CudaUpload()\nLavfiVk("hflip_vulkan").CudaDownload()',
                               'String(propGetInt("_Matrix")) + String(propGetInt("mine"))', lambda l: set(l) == {"17"}),
    "err_vk_token_in": lambda n: error(n, MV + src("yuv420p") + '.CudaUpload().Lavfi("hflip")', "CudaDownload()"),
    "err_vk_token_in_rgb": lambda n: error(n, MV + src("gbrp") + '.CudaUpload().Lavfi("hflip")', "CudaDownload()"),
    "err_vk_token_in_packed": lambda n: error(n, MV + src("bgra") + '.CudaUpload().Lavfi("hflip")', "CudaDownload()"),
    "err_vk_hint": lambda n: error(n, src("yuv420p") + '.Lavfi("hflip_vulkan")', "use LavfiVk"),
    "err_vk_packed": lambda n: error(n, MV + src("bgra") + '.LavfiVk("hflip_vulkan")', "cannot hold the format"),
    "err_vk_no_mvtools": lambda n: error(n, src("yuv420p") + '.LavfiVk("hflip_vulkan")', "mvtools_gpu was not found"),
    "vk_no_mvtools": lambda n: None if len((g := avs(n, src("yuv420p") + '.LavfiVk("hflip_vulkan,hwdownload,format=yuv420p")'))[1]) == N else g[2],
})
if not public_api(MVT):
    print(f"SKIPPED: the tests of token frames, no mvtools with the public GPU interface in {MVT} (set MVTOOLS_DIR)")
    CASES = {k: v for k, v in CASES.items() if "vk_" not in k or k in ("vk_in_lavfi", "err_vk_hint", "err_vk_no_mvtools", "vk_no_mvtools")}
if (OLD_MVT / "mvtools2.dll").exists():
    CASES.update({
        "err_vk_old_mvtools": lambda n: error(n, load_mvtools(OLD_MVT) + src("yuv420p") + '.LavfiVk("hflip_vulkan")', "mvtools_gpu is too old"),
        # its token frames: refused, not taken for a picture
        **{f"err_vk_old_token_{k}": lambda n, f=f, g=g: error(n, load_mvtools(OLD_MVT) + src(f) + ".CudaUpload()." + g, "is not supported (this mvtools_gpu is too old")
           for k, f, g in (("vk", "yuv420p", 'LavfiVk("hflip_vulkan,hwdownload,format=yuv420p")'), ("cpu", "yuv420p", 'Lavfi("hflip")'),
                           ("16bit", "yuv420p16le", 'Lavfi("hflip")'))},
        "vk_old_download": lambda n: None if (g := avs(n, load_mvtools(OLD_MVT) + src("yuv420p") + '.CudaUpload().CudaDownload().Lavfi("hflip")'))[1]
                           == ref(n, "yuv420p", "hflip", ONE, "yuv420p") else g[2] or "wrong pictures",
        "vk_old_mvtools": lambda n: None if (g := avs(n, load_mvtools(OLD_MVT) + src("yuv420p") + '.LavfiVk("hflip_vulkan,hwdownload,format=yuv420p")'))[1]
                          == ref(n, "yuv420p", "hflip", ONE, "yuv420p") else g[2] or "wrong pictures",
    })
else:
    print(f"SKIPPED: the tests with an old mvtools, none in {OLD_MVT} (set OLD_MVTOOLS_DIR)")


try:
    import bursts
    OUT.mkdir(exist_ok=True)
    CASES.update(bursts.Tests(OUT, REF, hear, error, PLUGIN).cases())
except ImportError:
    print("SKIPPED: the tests of LavfiDecodeFromPCM, they need numpy")


def one(name):
    t = time.time()
    try:
        r = CASES[name](name)
    except Exception as e:
        r = f"{type(e).__name__}: {e}"
    return name, r, time.time() - t


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default=HOST)
    ap.add_argument("names", nargs="*")
    a = ap.parse_args()
    HOST = a.host
    OUT.mkdir(exist_ok=True)
    names = [n for n in CASES if not a.names or any(p in n for p in a.names)]
    bad = 0
    with cf.ThreadPoolExecutor(max(4, (os.cpu_count() or 8) // 2)) as ex:
        for name, r, t in ex.map(one, names):
            bad += r is not None
            print(f"{'FAIL' if r else 'ok  '} {name} ({t:.1f}s){': ' + r if r else ''}", flush=True)
    print(f"{len(names) - bad} of {len(names)} passed")
    sys.exit(bad > 0)
