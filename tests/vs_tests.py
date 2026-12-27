"""Compares the plugin under VapourSynth with ffmpeg.exe, frame by frame (MD5).

  <python with vapoursynth> tests/vs_tests.py [--plugin path/to/avslavfi.dll] [name part ...]

The reference is the FFmpeg the plugin was built with (deps/ffmpeg-src/bin).
"""
import argparse, gc, hashlib, os, pathlib, random, subprocess, sys, threading, time
import vapoursynth as vs

ROOT = pathlib.Path(__file__).resolve().parent.parent
REF = os.environ.get("REF_FFMPEG", str(ROOT / "deps/ffmpeg-src/bin/ffmpeg.exe"))
core = vs.core
N = 60


def md5(f):
    h = hashlib.md5()
    for p in (1, 2, 0) if f.format.color_family == vs.RGB else range(f.format.num_planes):  # FFmpeg: G, B, R
        h.update(memoryview(f[p]).tobytes())  # (without the padding)
    return h.hexdigest()


def md5s(clip):
    """all frames, many requests at a time"""
    return [md5(f) for f in clip.frames(close=False)]


def asked(clip, numbers, at_a_time):
    """frames in this order, so many requests under way; {number: md5}"""
    out, errors, room, lock = {}, [], threading.Semaphore(at_a_time), threading.Lock()

    def done(f, e, n):
        with lock:
            if e:
                errors.append(e)
            else:
                out[n] = md5(f)
        room.release()

    for n in numbers:
        if not room.acquire(timeout=60):
            raise RuntimeError("no frame for 60 s: stuck")
        clip.get_frame_async(n, lambda f, e, n=n: done(f, e, n))
    for _ in range(at_a_time):
        if not room.acquire(timeout=60):
            raise RuntimeError("no frame for 60 s: stuck")
    if errors:
        raise errors[0]
    return out


def lines(cmd):
    p = subprocess.run([REF, "-v", "error"] + cmd + ["-f", "framemd5", "-"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    if p.returncode:
        raise RuntimeError("reference: " + p.stderr)
    return [l.split(",")[-1].strip() for l in p.stdout.splitlines() if l and l[0] != "#"]


def pattern(fmt, name="testsrc2", n=N):
    return f"{name}=s=320x240:r=25,format={fmt},trim=end_frame={n}"


def ref(graph, fmt="yuv420p", names=("testsrc2",), n=N, out=None):
    ins = "".join(f"{pattern(fmt, p, n)}[{i}];" for i, p in enumerate(names))
    labels = "".join(f"[{i}]" for i in range(len(names)))
    return lines(["-filter_complex", f"{ins}{labels}{graph},format={out or fmt}[o]", "-map", "[o]", "-fps_mode", "passthrough"])


def src(fmt="yuv420p", name="testsrc2", n=N):
    return core.lavfi.Source(pattern(fmt, name, n), frames=n)


def equal(got, want, tail=0):
    """tail: this many last frames may be missing in ffmpeg.exe's output (the plugin repeats the last one)"""
    if tail and 0 < len(got) - len(want) <= tail:
        want = want + [want[-1]] * (len(got) - len(want))
    if got != want:
        return f"{len(got)} frames, expected {len(want)}; first difference: {next((i for i, (a, b) in enumerate(zip(got, want)) if a != b), None)}"


def same(graph, fmt="yuv420p", names=("testsrc2",), out=None, tail=0, **args):
    clips = [src(fmt, p) for p in names]
    return equal(md5s(core.lavfi.Filter(clips, graph, **args)), ref(graph, fmt, names, out=out), tail)


def jumps(graph, n=400, make=None, **args):
    """scattered requests give the frames a run from start to end gives"""
    make = make or (lambda: core.lavfi.Filter(src(n=n), graph, **args))
    want = md5s(make())
    rnd = random.Random(1)
    for name, order, many in (
            ("one at a time", [rnd.randrange(len(want)) for _ in range(40)], 1),
            ("two places by turns", [p for i in range(40) for p in (20 + i, len(want) - 60 + i)], 8),
            ("scattered", [rnd.randrange(len(want)) for _ in range(80)], 24),
            ("backwards", range(len(want) - 1, len(want) - 80, -1), 24),
            ("the end", range(len(want) - 3, len(want)), 3)):
        got = asked(make(), order, many)
        bad = [i for i in got if got[i] != want[i]]
        if bad:
            return f"{name}: {len(bad)} of {len(got)} frames differ, e.g. {bad[:5]}"


def error(make, text):
    try:
        make()
    except vs.Error as e:
        return None if text in str(e) else f"expected '{text}', got: {e}"
    return f"expected '{text}', got no error"


def props(clip, check, n=0):
    p = dict(clip.get_frame(n).props)
    return None if check(p) else str(p)


def outputs():
    a = core.lavfi.Filter(src(), "split[a][b];[a]hflip[c];[b]vflip[d];[c]null;[d]null")
    if not isinstance(a, list) or len(a) != 2:
        return f"expected two clips: {a}"
    return equal(md5s(a[0]), ref("hflip")) or equal(md5s(a[1]), ref("vflip"))


def bad_input():
    """an error in an input frame comes out as an error, and the filter works on"""
    def f(n, f):
        if n == 30 and not fixed:
            raise ValueError("broken frame")
        return f
    fixed = []
    s = src()
    c = core.lavfi.Filter(s.std.ModifyFrame(s, f), "hqdn3d")
    e = error(lambda: c.get_frame(30), "broken frame")
    fixed.append(1)
    return e or equal([md5(c.get_frame(30))], ref("hqdn3d")[30:31])


def log():
    p = ROOT / "tests/out/vs.log"
    p.parent.mkdir(exist_ok=True)
    p.unlink(missing_ok=True)
    md5s(core.lavfi.Filter(src(), "hqdn3d", log=str(p)))
    import log_summary
    gc.collect()  # the file is complete when the filter is gone
    for _ in range(50):
        rows = log_summary.read(p)[1].get("1", [])
        if len(rows) >= N:
            break
        time.sleep(0.1)
    made, fed, opens = (sum(r[k] for r in rows) for k in ("made", "fed", "opens"))
    # (frame 0 may have been made while the filter was created)
    return None if {r["n"] for r in rows} == set(range(N)) and made <= N and fed <= N and opens == 0 else \
        f"{len(rows)} requests, {made} made, {fed} fed, {opens} restarts"


def interlaced(top):
    """25i, made of the fields of 50 moving pictures a second"""
    a = core.lavfi.Source("testsrc2=s=320x240:r=50,format=yuv420p", frames=2 * N).std.SeparateFields(tff=top)
    return a.std.SelectEvery(4, [0, 3]).std.DoubleWeave(tff=top).std.SelectEvery(2, 0)


def like_vs(got, want):
    """the same pictures and the same field properties"""
    a, b = ([(md5(f), f.props.get("_Field"), f.props.get("_FieldBased")) for f in c.frames(close=False)] for c in (got, want))
    return None if a == b else f"{len(a)} frames, expected {len(b)}: {a[:3]} {b[:3]}"


def separate(top):
    c = interlaced(top)
    s = core.lavfi.Filter(c, "separatefields")
    return like_vs(s, c.std.SeparateFields()) or like_vs(s.std.DoubleWeave().std.SelectEvery(2, 0), c)


def weave(top):
    c = interlaced(top).std.SeparateFields()
    return equal(md5s(core.lavfi.Filter(c, "weave" if top else "weave=first_field=bottom")), md5s(interlaced(top)))


def deint(top, graph):
    """the field order arrives: as with the order given by hand, and not as with the other one"""
    c = interlaced(top)
    got, tff, bff = (md5s(core.lavfi.Filter(c, graph + p)) for p in ("=1", "=1:parity=tff", "=1:parity=bff"))
    return "nothing to compare" if tff == bff else None if got == (tff if top else bff) else "wrong field order"


# ---- FilterVk, SourceVk

def on_gpu():
    """this VapourSynth has GPU frames the plugin can use"""
    return core.core_version.release_major >= 82 and any(d["usable"] for d in core.vulkan_devices)


def up(clip):
    return clip.std.GPUUpload()


def down(clip):
    if not clip.gpu_resident:
        raise RuntimeError("the output is not on the GPU")
    return clip.std.GPUDownload()


def vk(graph, like, fmt="yuv420p", names=("testsrc2",), out=None, upload=(0, 1), **args):
    """graph on GPU frames gives the pictures of the CPU graph `like` in ffmpeg.exe; upload: the clips that are on the GPU"""
    clips = [up(src(fmt, p)) if i in upload else src(fmt, p) for i, p in enumerate(names)]
    return equal(md5s(down(core.lavfi.FilterVk(clips, graph, **args))), ref(like, fmt, names, out=out))


def vk_chain():
    a, b = up(src()), src()
    for g in ("hflip", "vflip", "hflip", "transpose=1"):
        a, b = core.lavfi.FilterVk(a, g.replace("=", "_vulkan=") if "=" in g else g + "_vulkan"), core.lavfi.Filter(b, g)
    return equal(md5s(down(a)), md5s(b))


def vk_between():
    """GPU filters of VapourSynth before and after"""
    blur = lambda c: c.std.BoxBlur(hradius=3, vradius=2)
    want = up(core.lavfi.Filter(blur(up(src())).std.GPUDownload(), "hflip"))
    return equal(md5s(down(blur(core.lavfi.FilterVk(blur(up(src())), "hflip_vulkan")))), md5s(down(blur(want))))


def vk_outputs():
    a = core.lavfi.FilterVk(up(src()), "split[a][b];[a]hflip_vulkan[c];[b]vflip_vulkan,hwdownload,format=yuv420p[d]")
    if [c.gpu_resident for c in a] != [True, False]:
        return f"expected a GPU clip and a CPU clip: {a}"
    return equal(md5s(down(a[0])), ref("hflip")) or equal(md5s(a[1]), ref("vflip"))


def vk_props(gpu):
    s = interlaced(False).std.SetFrameProps(mine=7, _Matrix=9, _Transfer=16, _Primaries=9)
    s = s.std.ModifyFrame(s, lambda n, f: (g := f.copy(), g.props.__setitem__("number", n))[0])
    for c in core.lavfi.FilterVk(up(s) if gpu else s, "split[a][b];[a]null[c];[b]hflip_vulkan[d]"):
        bad = props(c, lambda p: (p["mine"], p["number"], p["_Matrix"], p["_Transfer"], p["_Primaries"], p["_FieldBased"]) == (7, 5, 9, 16, 9, 1), 5)
        if bad:
            return bad


def vk_jumps(graph, threads):
    before, core.num_threads = core.num_threads, threads
    try:
        return jumps(graph, make=lambda: down(core.lavfi.FilterVk(up(src(n=400)), graph)))
    finally:
        core.num_threads = before


def vk_bad_input():
    def f(n, f):
        if n == 30 and not fixed:
            raise ValueError("broken frame")
        return f
    fixed = []
    s = src()
    c = down(core.lavfi.FilterVk(up(s.std.ModifyFrame(s, f)), "hflip_vulkan"))
    e = error(lambda: c.get_frame(30), "broken frame")
    fixed.append(1)
    return e or equal([md5(c.get_frame(30))], ref("hflip")[30:31])


def vk_big():
    """more than a small budget holds (vk_small_budget)"""
    s = core.lavfi.Source("testsrc2=s=1920x1080:r=25,format=yuv444p16le", frames=100)
    a = up(s)
    for _ in range(3):
        a = core.lavfi.FilterVk(a, "hflip_vulkan")
    return equal(md5s(down(a)), md5s(core.lavfi.Filter(s, "hflip")))


def vk_small_budget():
    p = subprocess.run([sys.executable, __file__, "--plugin", a.plugin, "vk_big", "vk_chain", "vk_jumps_hflip_vulkan_24"],
                       env={**os.environ, "VS_VULKAN_MAX_VRAM_MB": "128"}, capture_output=True, text=True, timeout=600)
    return None if p.returncode == 0 and "3 of 3" in p.stdout else p.stdout + p.stderr


def memory():
    """private bytes of this process, bytes VapourSynth counts on the GPU"""
    import ctypes
    from ctypes import wintypes
    class Counters(ctypes.Structure):
        _fields_ = [("cb", wintypes.DWORD), ("faults", wintypes.DWORD)] + [(f"v{i}", ctypes.c_size_t) for i in range(9)]
    c = Counters(cb=ctypes.sizeof(Counters))
    k = ctypes.WinDLL("kernel32")
    k.GetCurrentProcess.restype = wintypes.HANDLE
    k.K32GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
    if not k.K32GetProcessMemoryInfo(k.GetCurrentProcess(), ctypes.byref(c), c.cb):
        raise ctypes.WinError()
    return c.v8, core.vulkan_device_info["allocated"]


def vk_freed():
    """filters made and freed again do not add up"""
    seen = []
    for i in range(60):
        c = core.lavfi.FilterVk(up(core.lavfi.Source("testsrc2=s=1280x720:r=25", frames=20)), "hflip_vulkan")
        md5s(down(core.lavfi.FilterVk(c, "vflip_vulkan"))[:6])
        del c
        gc.collect()
        if i in (29, 59):
            seen.append(memory())
    grown = [(b - a) >> 20 for a, b in zip(*seen)]
    return None if max(grown) < 60 else f"after 30 more: {grown[0]} MB of private memory, {grown[1]} MB on the GPU more"


VK_FORMATS = ["yuv420p", "yuv422p", "yuv444p", "yuv420p10le", "yuv422p10le", "yuv444p10le", "yuv420p12le", "yuv444p12le",
              "yuv420p16le", "yuv422p16le", "yuv444p16le", "gray", "gray10le", "gray16le", "gbrp", "gbrp10le", "gbrp16le",
              "grayf32le", "gbrpf32le"]
VK_JUMPS = {"hflip_vulkan": "hflip_vulkan", "bwdif_vulkan": "bwdif_vulkan=1",
            "hqdn3d": "hwdownload,format=yuv420p,hqdn3d,hwupload,hflip_vulkan"}
VK_TESTS = {  # GPU frames
    **{f"vk_{f}": lambda f=f: vk("hflip_vulkan", "hflip", f) for f in VK_FORMATS},
    "vk_cpu_clip": lambda: vk("hflip_vulkan", "hflip", upload=()),
    "vk_two_clips": lambda: vk("overlay_vulkan=x=16:y=32", "overlay=16:32", names=("testsrc2", "testsrc")),
    "vk_mixed_clips": lambda: vk("overlay_vulkan=x=16:y=32", "overlay=16:32", names=("testsrc2", "testsrc"), upload=(1,)),
    "vk_convert": lambda: None if (c := core.lavfi.FilterVk(up(src()), "libplacebo=format=yuv444p10")).gpu_resident
                          and c.format.id == vs.YUV444P10 and len(md5s(down(c))) == N else str(c),
    "vk_size": lambda: vk("transpose_vulkan=1", "transpose=1"),
    "vk_odd_width": lambda: vk("hwdownload,format=yuv444p,crop=201:101:0:0,hwupload,hflip_vulkan", "crop=201:101:0:0,hflip", "yuv444p"),
    "vk_chain": vk_chain,
    "vk_between_vs": vk_between,
    "vk_plain_filter": lambda: equal(md5s(core.lavfi.Filter(core.lavfi.FilterVk(up(src()), "hflip_vulkan"), "hqdn3d")), ref("hflip,hqdn3d")),
    "vk_two_outputs": vk_outputs,
    "vk_source": lambda: equal(md5s(down(core.lavfi.SourceVk(pattern("yuv420p") + ",hwupload,hflip_vulkan", frames=N))), ref("hflip")),
    "vk_count": lambda: vk("select='not(mod(n,3))',hflip_vulkan", "select='not(mod(n,3))',hflip", count=True),
    "vk_no_cache": lambda: vk("hflip_vulkan", "hflip", cache=1),
    "vk_props_gpu": lambda: vk_props(True),
    "vk_props_cpu": lambda: vk_props(False),
    **{f"vk_jumps_{k}_{t}": lambda g=g, t=t: vk_jumps(g, t) for k, g in VK_JUMPS.items() for t in (24, 3)},
    "vk_bad_input": vk_bad_input,
    "vk_error_nv12": lambda: error(lambda: core.lavfi.FilterVk(up(src()), "libplacebo=format=nv12,hflip_vulkan"), "nv12, which VapourSynth does not have"),
    "vk_error_format": lambda: error(lambda: core.lavfi.FilterVk(up(blank(format=vs.YUV411P8)), "hflip_vulkan"), "Convert it first"),
    "vk_big": vk_big,
    "vk_small_budget": vk_small_budget,
    "vk_freed": vk_freed,
}

INT = ["yuv420p", "yuv422p", "yuv444p", "yuv411p", "yuv410p", "yuv440p", "gray", "gbrp"]
HIGH = [f"{f}{b}le" for b in (9, 10, 12, 14, 16) for f in ("yuv420p", "yuv422p", "yuv444p", "gray", "gbrp")]
blank = lambda **a: core.std.BlankClip(width=320, height=240, length=20, **a)

TESTS = {
    **{f"fmt_{f}": lambda f=f: equal(md5s(src(f)), lines(["-filter_complex", pattern(f) + "[o]", "-map", "[o]"])) or same("null", f)
       for f in INT + HIGH + ["grayf32le", "gbrpf32le"]},
    **{f"graph_{g.split('=')[0]}": lambda g=g: same(g) for g in
       ("hflip", "gblur=2", "hqdn3d", "scale=200:100", "tmix=3", "drawbox=10:10:50:50", "eq=contrast=1.5", "negate", "yadif", "atadenoise")},
    "odd_width": lambda: same("scale=201:101,format=yuv444p", out="yuv444p"),
    "crop_unaligned": lambda: equal(md5s(core.lavfi.Filter(src("yuv444p").std.Crop(left=13, top=3), "null")), ref("crop=307:237:13:3", "yuv444p")),
    "format_change": lambda: same("format=yuv444p10le", out="yuv444p10le"),
    "double_rate": lambda: same("yadif=1", tail=1),
    "fps_up": lambda: same("fps=50"),
    "fps_down": lambda: same("fps=10"),
    "two_inputs": lambda: same("blend=all_mode=average", names=("testsrc2", "smptebars")),
    "two_outputs": outputs,
    "select_count": lambda: same("select='not(mod(n,3))'", count=True),
    "reverse": lambda: same("reverse"),
    "drawtext_n": lambda: same(r"drawtext=fontfile=C\\:/Windows/Fonts/arial.ttf:text=%{n}:fontsize=40"),
    "chain": lambda: equal(md5s(core.lavfi.Filter(core.lavfi.Filter(core.lavfi.Filter(src(), "hqdn3d"), "yadif"), "gblur")),
                           ref("hqdn3d,yadif,gblur")),
    "between_vs": lambda: equal(md5s(core.lavfi.Filter(core.lavfi.Filter(src(), "hqdn3d").std.FlipVertical(), "hqdn3d")),
                                ref("hqdn3d,vflip,hqdn3d")),
    "no_cache": lambda: same("hqdn3d", cache=1),
    "one_thread": lambda: same("gblur", threads=1),
    "jumps_gblur": lambda: jumps("gblur"),
    "jumps_yadif": lambda: jumps("yadif=1"),
    "jumps_tmix": lambda: jumps("tmix=5"),
    "jumps_fps": lambda: jumps("fps=50"),
    "jumps_hqdn3d": lambda: jumps("hqdn3d"),
    "jumps_cache_1": lambda: jumps("tmix=5", cache=1),
    "jumps_short_end": lambda: jumps("trim=end_frame=300", frames=400, preroll=2),
    "jumps_shifted": lambda: jumps("setpts=PTS+100", frames=400, preroll=2),
    "error_graph": lambda: error(lambda: core.lavfi.Filter(src(), "nosuchfilter"), "nosuchfilter"),
    "error_length": lambda: error(lambda: core.lavfi.Source("testsrc2"), "needs its length"),
    "error_unused": lambda: error(lambda: core.lavfi.Filter([src(), src()], "hflip"), "does not use clip 1"),
    "error_sound": lambda: error(lambda: core.lavfi.Source("sine", duration=1.0), "only pictures"),
    "error_two_lengths": lambda: error(lambda: core.lavfi.Filter(src(), "hflip", frames=3, count=True), "only one of"),
    "error_float_yuv": lambda: error(lambda: core.lavfi.Filter(blank(format=vs.YUV444PS), "hflip"), "no counterpart"),
    "error_input": bad_input,
    "prop_kept": lambda: props(core.lavfi.Filter(blank().std.SetFrameProps(mine=7), "hflip"), lambda p: p.get("mine") == 7),
    "prop_matrix": lambda: props(core.lavfi.Filter(blank(format=vs.YUV420P8).std.SetFrameProps(_Matrix=9, _Transfer=16, _Primaries=9), "hflip"),
                                 lambda p: (p["_Matrix"], p["_Transfer"], p["_Primaries"]) == (9, 16, 9)),
    "prop_range": lambda: props(core.lavfi.Filter(blank(format=vs.RGB24).resize.Bilinear(format=vs.YUV444P8, matrix=1, range=1), "null"),
                                lambda p: p.get("_Range", 1 - p.get("_ColorRange", 1)) == 1),
    "prop_range_limited": lambda: props(core.lavfi.Filter(blank(format=vs.RGB24).resize.Bilinear(format=vs.YUV444P8, matrix=1), "null"),
                                        lambda p: p.get("_Range", 1 - p.get("_ColorRange", 9)) == 0),
    "prop_range_out": lambda: props(core.lavfi.Filter(blank(format=vs.RGB24).resize.Bilinear(format=vs.YUV444P8, matrix=1), "scale=out_range=full"),
                                    lambda p: p.get("_Range", 1 - p.get("_ColorRange", 1)) == 1),
    "prop_field": lambda: props(core.lavfi.Filter(blank(format=vs.YUV420P8).std.SetFieldBased(1), "null"), lambda p: p["_FieldBased"] == 1),
    "prop_field_yadif": lambda: props(core.lavfi.Filter(blank(format=vs.YUV420P8).std.SetFieldBased(2), "yadif"), lambda p: p["_FieldBased"] == 0),
    **{f"field_separate_{o}": lambda t=t: separate(t) for o, t in (("tff", True), ("bff", False))},
    **{f"field_weave_{o}": lambda t=t: weave(t) for o, t in (("tff", True), ("bff", False))},
    **{f"field_null_{o}": lambda t=t: like_vs(core.lavfi.Filter(c := interlaced(t).std.SeparateFields(), "null"), c)
       for o, t in (("tff", True), ("bff", False))},
    **{f"field_{g}_{o}": lambda t=t, g=g: deint(t, g) for g in ("yadif", "bwdif") for o, t in (("tff", True), ("bff", False))},
    "prop_duration": lambda: props(core.lavfi.Filter(blank(fpsnum=25, fpsden=1), "fps=50"), lambda p: (p["_DurationNum"], p["_DurationDen"]) == (1, 50)),
    "prop_measured": lambda: props(core.lavfi.Filter(blank(format=vs.YUV420P8), "signalstats"), lambda p: "lavfi_signalstats_YAVG" in p),
    "log": log,
    # FilterVk without GPU frames of VapourSynth: works in every version (with a Vulkan driver)
    "vkcpu_download": lambda: equal(md5s(core.lavfi.FilterVk(src(), "hflip_vulkan,hwdownload,format=yuv420p")), ref("hflip")),
    "vkcpu_source": lambda: equal(md5s(core.lavfi.SourceVk(pattern("yuv420p") + ",hwupload,hflip_vulkan,hwdownload,format=yuv420p", frames=N)), ref("hflip")),
    "vkcpu_error_filter": lambda: error(lambda: core.lavfi.FilterVk(src(), "hflip"), "a filter in the graph that does not work on Vulkan frames"),
    "vkcpu_error_plain": lambda: error(lambda: core.lavfi.Filter(src(), "hflip_vulkan"), "use FilterVk"),
    "version": lambda: None if "avslavfi" in (v := core.lavfi.Version()) else v,
}

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--plugin", default=str(ROOT / "build/bin/avslavfi.dll"))
    ap.add_argument("--threads", type=int)
    ap.add_argument("names", nargs="*")
    a = ap.parse_args()
    core.std.LoadPlugin(a.plugin)
    if a.threads:
        core.num_threads = a.threads
    if on_gpu():
        TESTS.update(VK_TESTS)
    else:
        TESTS["vkcpu_error_gpu_output"] = lambda: error(lambda: core.lavfi.FilterVk(src(), "hflip_vulkan"), "R82")
        print(f"SKIPPED {len(VK_TESTS)} tests of GPU frames: they need VapourSynth R82 or newer and a Vulkan 1.4 device")
    bad = ran = 0
    for name, test in TESTS.items():
        if a.names and not any(x in name for x in a.names):
            continue
        t = time.time()
        try:
            r = test()
        except Exception as e:
            r = f"{type(e).__name__}: {e}"
        ran += 1
        bad += bool(r)
        print(f"{'FAIL' if r else 'ok  '} {name} ({time.time() - t:.1f} s){': ' + r if r else ''}", flush=True)
    print(f"{ran - bad} of {ran} passed, {core.num_threads} threads, {str(core).splitlines()[2].strip()}")
    sys.stdout.flush()
    os._exit(bad > 0)
