"""Compares the plugin with ffmpeg.exe, frame by frame (MD5).

  python tests/run_tests.py [--host ffmpeg-with-avisynth] [name part ...]

The reference is the FFmpeg the plugin was built with (deps/ffmpeg-src/bin). The host that opens the .avs scripts is
another ffmpeg.exe, built with AviSynth support (default: the one in PATH).
"""
import argparse, concurrent.futures as cf, os, pathlib, re, subprocess, sys, time

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "tests" / "out"
REF = os.environ.get("REF_FFMPEG", str(ROOT / "deps/ffmpeg-src/bin/ffmpeg.exe"))
PLUGIN = ROOT / "build/bin/avslavfi.dll"
N = 60
HOST = "ffmpeg"


def run(cmd):
    p = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=60, stdin=subprocess.DEVNULL)
    return p.returncode, p.stdout, p.stderr


def md5s(text):
    return [l.split(",")[-1].strip() for l in text.splitlines() if l and l[0] != "#"]


def avs(name, script):
    f = OUT / f"{name}.avs"
    f.write_text(f'LoadPlugin("{PLUGIN}")\n{script}\n')
    rc, out, err = run([HOST, "-v", "error", "-i", str(f), "-map", "0:v", "-f", "framemd5", "-"])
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


def error(name, script, text):
    rc, got, err = avs(name, script)
    return None if text in err else f"expected '{text}', got: {err.strip() or 'no error'}"


def prop(name, script, expr, check):
    f = OUT / f"{name}.txt"
    f.unlink(missing_ok=True)
    rc, got, err = avs(name, f'{script}\nWriteFile("{f}", """{expr}""")')
    lines = f.read_text().split("\n") if f.exists() else []
    return None if lines and check([l for l in lines if l]) else f"{lines[:3]} {err}"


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
    "reverse": lambda n: same(n, "hqdn3d", post=".Reverse()", pick=rev),
    "reverse_small_cache": lambda n: same(n, "hqdn3d", args=", cache=1", post=".Reverse()", pick=rev),
    "trim_after": lambda n: same(n, "hqdn3d", post=".Trim(41, 0)", pick=lambda w: w[41:]),
    "shuffle": lambda n: same(n, "hqdn3d", args=", cache=2", post=shuffle, pick=shuffled),
    "shuffle_yadif": lambda n: same(n, "yadif", args=", cache=2", post=shuffle, pick=shuffled),
    "preroll_reverse": lambda n: same(n, "gblur", args=", cache=1, preroll=2", post=".Reverse()", pick=rev),
    "preroll_temporal": lambda n: same(n, "yadif", args=", cache=2, preroll=4", post=shuffle, pick=shuffled),
    "prefetch": lambda n: same(n, "hqdn3d", post=".TemporalSoften(2, 0, 0).Prefetch(4)"),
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


def sound_jumps(name, graph, args=""):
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
    rc, out, err = run([REF, "-v", "error", "-i", str(f), "-filter_complex", ref_graph, "-pix_fmt", "yuv420p", "-f", "framemd5", "-"])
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
    "a_jump_exact": lambda n: sound_jumps(n, "highpass=f=200"),
    "a_jump_loudnorm": lambda n: sound_jumps(n, "loudnorm=I=-23,aresample=48000"),
    "a_jump_late": lambda n: sound_jumps(n, "volume=0.5,pan=stereo|c0=c1|c1=c0"),
    "a_jump_eval": lambda n: sound_jumps(n, "volume=volume='abs(sin(t))':eval=frame"),
    "a_jump_resample": lambda n: sound_jumps(n, "aresample=44100,aresample=48000"),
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


# Every filter of the look-back table: far jumps (graphs that start late) against a run that always starts at 0.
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


def table():
    t = (ROOT / "src/core/lookback.cpp").read_text()
    spatial = re.findall(r'"(\w+)"', t[t.index("kSpatial[]"):t.index("struct Temporal")])
    return spatial + re.findall(r'\{"(\w+)", \d', t)


def jumps(name, graph, fmt="yuv420p", clips=1, args="", rate=10, full_args=""):
    """late starts give what a run from the start gives"""
    s = f"a = {src(fmt)}\nb = {src(fmt, 'mandelbrot').replace('r=25', f'r={rate}')}\n"
    c = "a, b" if clips == 2 else "a, a, b" if clips == 3 else "a"
    rc, full, err = avs(name + "_full", f'{s}Lavfi({c}, "{graph}", preroll=-1{full_args})')
    fpos = [j * (len(full) // N) for j in JUMPS]
    pick = " + ".join(f"c.Trim({j}, {-2 if j + 1 < len(full) else -1})" for j in fpos)
    rc2, got, err2 = avs(name, f'{s}c = Lavfi({c}, "{graph}", cache=1{args})\n{pick}')
    want = [m for j in fpos for m in full[j:j + 2]]
    if not full or got != want:
        bad = [i // 2 for i, (x, y) in enumerate(zip(got, want)) if x != y]
        return f"{len(got)}/{len(want)} frames, jumps {[fpos[i] for i in bad if i < len(fpos)]} {err}{err2}"


AUDIO = {"aformat": "sample_fmts=dblp", "amerge": None, "anull": "", "asplit": "[a][b];[a][b]amix", "dcshift": "0.1",
         "channelmap": "1|0", "channelsplit": "[a][b];[b][a]join=inputs=2", "join": None, "pan": "stereo|c0=c1|c1=c0",
         "volume": "0.5"}


def entry(f):
    if f in AUDIO:
        a = AUDIO[f]
        g = f"[0:a][0:a]{f},pan=stereo|c0=c0|c1=c3" if a is None else f + ("=" if a and a[0] != "[" else "") + a
        return lambda n: sound_jumps(n, g)
    a = ARGS.get(f, "")
    fmt, a = a if isinstance(a, tuple) else ("yuv420p", a)
    if f == "maskedmerge":
        return lambda n: jumps(n, f, clips=3, rate=25)
    if f in TWO_IN:
        return lambda n: jumps(n, TWO_IN[f], clips=2, rate=25 if "stack" in f else 10)
    return lambda n: jumps(n, f + ("" if not a or a[0] == "[" else "=") + a, fmt)


CASES.update({f"back_{f}": entry(f) for f in table()})
CASES.update({
    # starting late would be wrong here: has to run from the start
    "late_frame_number": lambda n: jumps(n, "hue=h=n*3"),
    "late_enable_n": lambda n: jumps(n, "hflip=enable='gt(n,20)'"),
    "late_unknown": lambda n: jumps(n, "hqdn3d,gblur"),
    "late_setpts": lambda n: jumps(n, "setpts=PTS-STARTPTS,gblur", args=", preroll=2"),
    "late_trim": lambda n: same(
        n, "trim=start_frame=5", args=", frames=55, cache=1, preroll=2", post=".Reverse()", pick=rev),
    "late_mixed_rates": lambda n: jumps(n, "hstack", clips=2, args=", frames=60, preroll=2", full_args=", frames=60"),
    "late_inner_rate": lambda n: jumps(n, "[0:v]fps=10[x];[1:v][x]hstack", clips=2, rate=25, args=", preroll=2"),
    "late_tblend_chain": lambda n: jumps(n, "tblend=average,yadif=1"),
    "late_chain": lambda n: jumps(n, "yadif=1,tmix=4,scale=200:100,fps=25"),
})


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
