"""Compares the plugin under VapourSynth with ffmpeg.exe, frame by frame (MD5), sound sample by sample.

  <python with vapoursynth> tests/vs_tests.py [--plugin path/to/avslavfi.dll] [name part ...]

The reference is the FFmpeg the plugin was built with (deps/ffmpeg-src/bin).
"""
import argparse, gc, hashlib, os, pathlib, random, re, subprocess, sys, threading, time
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


def asked(clip, numbers, at_a_time, md5=md5):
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


def sparse(step):
    """skipped frames, two filters with a memory: no request in disorder may look like a jump"""
    make = lambda: core.lavfi.Filter(core.lavfi.Filter(src(n=400), "hqdn3d"), "hqdn3d")[1::step]
    want = with_threads(1, lambda: md5s(make()))
    for t in (4, 24, 4, 24):
        got = with_threads(t, lambda: md5s(make()))
        if got != want:
            return f"{t} threads: {sum(a != b for a, b in zip(got, want))} of {len(want)} frames differ"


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
    c = core.lavfi.Filter(s.std.ModifyFrame(s, f), "hqdn3d", preroll=-1)  # (with few threads frame 30 is a jump)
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


# ---- sound

SWEEP = "aevalsrc=exprs='0.5*sin(300*t*t)|0.4*sin(2000*t)*gt(mod(t\\,1)\\,0.5)':s=48000:c=stereo:d={d}"
TONES = "|".join(f"0.{i + 2}*sin({700 * (i + 1)}*t)" for i in range(8))
SIX = "aevalsrc=exprs='" + "|".join(TONES.split("|")[:6]) + "':s=48000:c={c}:d={d}"
RAW = {"s16": "s16le", "s32": "s32le", "flt": "f32le"}


def tone(graph=SWEEP, fmt="flt", d=3, **k):
    return graph.format(d=d, **k) + f",aformat=sample_fmts={fmt}"


def packed(f):
    """a sound frame as bytes, interleaved"""
    data = [memoryview(c).tobytes() for c in f]
    size, out = f.bytes_per_sample, bytearray(sum(map(len, data)))
    for c, x in enumerate(data):
        for b in range(size):
            out[c * size + b::len(data) * size] = x[b::size]
    return bytes(out)


def heard(node):
    return b"".join(packed(f) for f in node.frames(close=False))


def ref_sound(graph, fmt="flt"):
    """graph: with its sources; the first output without a label"""
    p = subprocess.run([REF, "-v", "error", "-filter_complex", graph, "-c:a", "pcm_" + RAW[fmt], "-f", RAW[fmt], "-"],
                       capture_output=True, stdin=subprocess.DEVNULL)
    if p.returncode:
        raise RuntimeError("reference: " + p.stderr.decode(errors="replace"))
    return p.stdout


def alike(got, want):
    if got != want:
        d = next((i for i, (a, b) in enumerate(zip(got, want)) if a != b), min(len(got), len(want)))
        return f"{len(got)} bytes, expected {len(want)}; first difference at byte {d}"
    return None if any(got) else "silence"


def play(graph, fmt="flt", out=None, src=SWEEP, inputs=1, d=3, cut=None, **args):
    """Filter on sound against ffmpeg.exe; cut: samples of stereo that count, the plugin keeps the length of the input"""
    a = [core.lavfi.Source(tone(src, fmt, d + i), duration=float(d + i)) for i in range(inputs)]
    c = core.lavfi.Filter(audio=a, graph=graph, **args)
    want = ref_sound("".join(f"{tone(src, fmt, d + i)}[{i}:a];" for i in range(inputs)) +
                     (graph if inputs > 1 else "[0:a]" + graph), out or fmt)
    size = c.bytes_per_sample * c.num_channels
    if cut:
        want = want[:cut * size].ljust(cut * size, b"\0")
    kind = {"s16": (vs.INTEGER, 16), "s32": (vs.INTEGER, 32), "flt": (vs.FLOAT, 32)}[out or fmt]
    if (c.sample_type, c.bits_per_sample) != kind or c.num_samples * size != len(want):
        return f"wrong format or length: {c}, expected {len(want) // size} samples"
    return alike(heard(c), want)


def source_sound(graph, fmt, duration, layout):
    c = core.lavfi.Source(graph, duration=duration)
    if [int(x) for x in c.channels] != layout:
        return f"channels {c.channels}"
    return alike(heard(c), ref_sound(graph, fmt))


def sound_jumps(make):
    want = [packed(f) for f in make().frames(close=False)]
    rnd, n = random.Random(1), len(want)
    for name, order, many in (
            ("one at a time", [rnd.randrange(n) for _ in range(30)], 1),
            ("two places by turns", [p for i in range(30) for p in (5 + i, n - 40 + i)], 8),
            ("scattered", [rnd.randrange(n) for _ in range(80)], 24),
            ("shuffled", rnd.sample(range(n), n), 24),
            ("backwards", range(n - 1, n - 60, -1), 24),
            ("the end", range(n - 3, n), 3)):
        got = asked(make(), order, many, packed)
        bad = [i for i in got if got[i] != want[i]]
        if bad:
            return f"{name}: {len(bad)} of {len(got)} frames differ, e.g. {bad[:5]}"
    return None if any(map(any, want)) else "silence"


def with_threads(n, test):
    before, core.num_threads = core.num_threads, n
    try:
        return test()
    finally:
        core.num_threads = before


def filter_jumps(graph, inputs=1, seconds=30, **args):
    a = core.std.BlankAudio(samplerate=48000, length=seconds * 48000 - 1000, bits=32, sampletype=vs.FLOAT, waveform="sine", amplitude=0.5, frequency=441.37)
    return sound_jumps(lambda: core.lavfi.Filter(audio=[a] * inputs, graph=graph, **args))


def bits(b):
    """17 to 31 bit arrive unchanged, as the top of 32"""
    a = core.std.BlankAudio(bits=b, length=9000, sampletype=vs.INTEGER, waveform="sine", amplitude=0.5, frequency=440)
    c = core.lavfi.Filter(audio=a, graph="anull")
    return f"{c.bits_per_sample} bit" if c.bits_per_sample != 32 else alike(heard(c), heard(a))


def both():
    r = core.lavfi.Filter(src(), "[0:v]hflip[v];[0:a]volume=0.5[a]", audio=core.lavfi.Source(tone(d=2.4), duration=2.4))
    if sorted(r) != ["audio", "clip"]:
        return f"expected clip and audio: {r}"
    return equal(md5s(r["clip"]), ref("hflip")) or alike(heard(r["audio"]), ref_sound(tone(d=2.4) + ",volume=0.5"))


def both_vulkan():
    r = core.lavfi.FilterVk(src(), "[0:v]hflip_vulkan,hwdownload,format=yuv420p[v];[0:a]volume=0.5[a]", audio=core.lavfi.Source(tone(d=2.4), duration=2.4))
    return equal(md5s(r["clip"]), ref("hflip")) or alike(heard(r["audio"]), ref_sound(tone(d=2.4) + ",volume=0.5"))


def both_source():
    r = core.lavfi.Source("testsrc2=s=320x240:r=25[v];sine=r=48000[a]", frames=50)
    return None if (r["clip"].num_frames, r["audio"].num_samples) == (50, 96000) else str(r)


def two_sounds():
    r = core.lavfi.Filter(audio=core.lavfi.Source(tone(), duration=3.0), graph="asplit[a][b];[a]volume=0.5[c];[b]volume=0.25[d]")
    if not isinstance(r, list) or len(r) != 2:
        return f"expected two nodes: {r}"
    return alike(heard(r[0]), ref_sound(tone() + ",volume=0.5")) or alike(heard(r[1]), ref_sound(tone() + ",volume=0.25"))


def picture_of(graph, d=6.0):
    """sound in, picture out"""
    make = lambda: core.lavfi.Filter(audio=core.lavfi.Source(tone(d=d), duration=d), graph=graph, preroll=-1)
    return equal(md5s(make()), lines(["-filter_complex", f"{tone(d=d)},{graph}[o]", "-map", "[o]", "-fps_mode", "passthrough"]), 3) or \
        jumps(graph, make=make)


def short_end():
    """the last frame has the rest"""
    for n in (1, 3071, 3072, 3073, 10000):
        c = core.lavfi.Filter(audio=core.std.BlankAudio(length=n, sampletype=vs.FLOAT, bits=32, waveform="sine"), graph="volume=0.5")
        sizes = [len(f[0]) for f in c.frames(close=False)]
        if c.num_samples != n or sizes != [3072] * (n // 3072) + [n % 3072] * (n % 3072 > 0):
            return f"{n} samples: {c.num_samples} in {sizes}"


def bad_sound():
    """an error in an input frame comes out as an error, and the filter works on"""
    quiet, loud = (core.std.BlankAudio(length=3072 * 40, waveform="sine", amplitude=x) for x in (0.01, 0.9))
    good = core.std.AudioSplice([quiet, loud] + [quiet] * 8)
    for g, preroll in ("volume=0.5", 0), ("highpass=f=200", -1):
        c, want = (core.lavfi.Filter(audio=core.std.AudioGain(good, [x], overflow_error=1), graph=g, preroll=preroll) for x in (2.0, 1.0))
        c.get_frame(3)
        e = error(lambda: c.get_frame(50), "clipping")
        if e or c.get_frame(20)[0].tolist() == want.get_frame(20)[0].tolist() or not any(packed(c.get_frame(20))):
            return e or "wrong samples after the error"
        if not preroll and not any(packed(c.get_frame(350))):  # (a jump: more than 10 s)
            return "nothing after the broken part"


def sound_log():
    """a run with many threads never starts the graph again"""
    p = ROOT / "tests/out/vs_sound.log"
    p.parent.mkdir(exist_ok=True)
    p.unlink(missing_ok=True)
    n = 0
    for g in ("highpass=f=200", "volume=0.5"):
        c = core.lavfi.Filter(audio=core.lavfi.Source(tone(d=60), duration=60.0), graph=g, log=str(p))
        n += c.num_frames
        heard(c)
    del c
    import log_summary
    gc.collect()  # the file is complete when the filters are gone
    for _ in range(50):
        rows = [r for x in log_summary.read(p)[1].values() for r in x]
        if len(rows) >= n:
            break
        time.sleep(0.1)
    opens = sum(r["opens"] for r in rows)
    return None if len(rows) == n and not opens else f"{len(rows)} requests of {n}, {opens} restarts"


def wide(layout, count):
    c = core.lavfi.Source(f"anoisesrc=seed=1:r=48000,pan={layout}|" + "|".join(f"c{i}={(i + 1) / 32}*c0" for i in range(count)), duration=0.5)
    str(c), heard(c)
    return None if c.num_channels == count else str(c)


SOUND_TESTS = {
    "a_sine": lambda: source_sound("sine=f=440:r=48000:d=3", "s16", 3.0, [2]),
    "a_noise": lambda: source_sound("anoisesrc=seed=7:r=44100:d=3,aformat=sample_fmts=flt", "flt", 3.0, [2]),
    "a_stereo": lambda: source_sound(tone(), "flt", 3.0, [0, 1]),
    "a_51": lambda: source_sound(tone(SIX, c="5.1"), "flt", 3.0, [0, 1, 2, 3, 4, 5]),
    "a_51_side": lambda: source_sound(tone(SIX, c="5.1(side)"), "flt", 3.0, [0, 1, 2, 3, 9, 10]),
    "a_51_through": lambda: play("volume=0.5", src=SIX.replace("{c}", "5.1(side)")),
    "a_51_swap": lambda: play("channelmap=5|4|3|2|1|0:5.1", src=SIX.replace("{c}", "5.1")),
    "a_channels_24": lambda: wide("22.2", 24),
    "a_channels_unnamed": lambda: wide("11C", 11),
    "a_error_channels": lambda: error(lambda: wide("26C", 26), "at most 25"),
    **{f"a_volume_{f}": lambda f=f: play("volume=0.5" + ":precision=fixed" * (f != "flt"), f) for f in RAW},
    **{f"a_{b}bit": lambda b=b: bits(b) for b in (17, 20, 24, 31, 32)},
    "a_8bit_out": lambda: play("aformat=sample_fmts=u8", out="s16"),
    "a_to_double": lambda: play("aformat=sample_fmts=dbl,volume=0.3:precision=double", "s16", "flt"),
    "a_afade": lambda: play("afade=t=in:d=1,afade=t=out:st=2:d=1"),
    "a_chain": lambda: play("equalizer=f=1000:g=6:w=1,acompressor,alimiter"),
    "a_loudnorm": lambda: play("loudnorm=I=-23,aresample=48000", d=10, cut=480000),
    "a_atempo": lambda: play("atempo=2", count=True),
    "a_resample": lambda: play("aresample=44100", cut=3 * 44100),
    "a_atrim": lambda: play("atrim=start=1:end=2", duration=1.0),
    "a_pan_mono": lambda: play("pan=mono|c0=0.5*c0+0.5*c1"),
    "a_amix": lambda: play("[0:a][1:a]amix", inputs=2, count=True),
    "a_amerge": lambda: play("[0:a][1:a]amerge,pan=stereo|c0=c0|c1=c3", inputs=2, count=True),
    "a_same_twice": lambda: alike(heard(core.lavfi.Filter(audio=core.lavfi.Source(tone(), duration=3.0), graph="[0:a][0:a]amerge,pan=stereo|c0=c0|c1=c3")),
                                  ref_sound(tone())),
    "a_reverse": lambda: play("areverse"),
    "a_two_outputs": two_sounds,
    "a_short_end": short_end,
    "a_error_in": bad_sound,
    "a_log": sound_log,
    "a_measured": lambda: props(core.lavfi.Filter(audio=core.lavfi.Source(tone(), duration=3.0), graph="aphasemeter=video=0"),
                                lambda p: "lavfi_aphasemeter_phase" in p, 3),
    "a_between_vs": lambda: alike(heard(core.lavfi.Filter(audio=core.std.AudioTrim(core.lavfi.Source(tone(), duration=3.0), first=1000), graph="volume=0.5")),
                                  ref_sound(tone() + ",atrim=start_sample=1000,volume=0.5")),
    **{f"a_jumps_{k}_{t}": lambda g=g, i=i, t=t, d=d: with_threads(t, lambda: filter_jumps(g, i, d)) for t in (24, 3) for k, g, i, d in (
        ("volume", "volume=0.5", 1, 30),
        ("two", "[0:a]volume=0.4[a];[a][1:a]amerge,pan=stereo|c0=c0|c1=c3", 2, 30))},
    **{f"a_jumps_preroll_{t}": lambda t=t: with_threads(t, lambda: filter_jumps("[0:a]volume=0.4[a];[a][1:a]amerge,pan=stereo|c0=c0|c1=c3", 2, preroll=0))
       for t in (24, 3)},
    **{f"a_jumps_{k}_{t}": lambda g=g, t=t, d=d: with_threads(t, lambda: filter_jumps(g, 1, d, preroll=-1)) for t in (24, 3) for k, g, d in (
        ("highpass", "highpass=f=200", 30), ("loudnorm", "loudnorm=I=-23,aresample=48000", 12))},
    "a_jumps_count": lambda: filter_jumps("atempo=1.5", count=True),
    "a_jumps_source": lambda: sound_jumps(lambda: core.lavfi.Source(tone(d=15), duration=15.0)),
    "av_both": both,
    "av_both_source": both_source,
    "av_showwaves": lambda: picture_of("showwaves=s=320x240:r=25,format=yuv420p"),
    "av_showvolume": lambda: picture_of("showvolume=r=25,format=yuv444p"),
    "av_picture_only": lambda: equal(md5s(core.lavfi.Filter(src(), "[0:v]hflip", audio=core.std.BlankAudio())), ref("hflip")),
    "av_positional": lambda: equal(md5s(src().lavfi.Filter("hflip")), ref("hflip")) or equal(md5s(core.lavfi.Filter(src(), "hflip", 3, N)), ref("hflip")),
    "av_frames": lambda: None if (c := core.lavfi.Filter(src(), "[0:a]volume=2", frames=10, audio=core.std.BlankAudio(samplerate=48000, length=480000))).num_samples == 19200 else str(c),
    "av_signature": lambda: None if [*__import__("inspect").signature(core.lavfi.Filter).parameters][:2] == ["clips", "graph"] else "signature",
    "av_error_graph": lambda: error(lambda: core.lavfi.Filter(src()), "graph is missing"),
    "a_error_length": lambda: error(lambda: core.lavfi.Source("sine"), "needs its length"),
    "a_error_frames": lambda: error(lambda: core.lavfi.Source("sine", frames=50), "duration=seconds"),
    "a_error_atempo": lambda: error(lambda: core.lavfi.Filter(audio=core.std.BlankAudio(), graph="atempo=2"), "length is not known"),
    "a_error_none": lambda: error(lambda: core.lavfi.Filter(src(), "volume=2"), "clips with audio"),
    "a_error_label": lambda: error(lambda: core.lavfi.Filter(src(), "[0:a]volume=2"), "has no audio"),
    "a_error_no_input": lambda: error(lambda: core.lavfi.Filter(graph="volume=2"), "more than there are clips"),
    "burst_err_channels": lambda: error(lambda: core.lavfi.DecodeFromPCM(core.std.BlankAudio(channels=[2])), "must have the 2 channels"),
    "burst_err_float": lambda: error(lambda: core.lavfi.DecodeFromPCM(core.std.BlankAudio(sampletype=vs.FLOAT, bits=32)), "unchanged 16, 24 or 32 bit"),
    "burst_err_count": lambda: error(lambda: core.lavfi.DecodeFromPCM(core.std.BlankAudio(), channels=26), "1 to 25"),
    "burst_default": lambda: None if [int(x) for x in core.lavfi.DecodeFromPCM(core.std.BlankAudio()).channels] == [0, 1, 2, 3, 4, 5, 9, 10] else "channels",
}


def burst_tests():
    """those of run_tests.py, with their scripts turned into calls"""
    try:
        import numpy as np
        import bursts
    except ImportError:
        print("SKIPPED: the tests of DecodeFromPCM with data, they need numpy")
        return {}

    class Bursts(bursts.Tests):
        def node(self, script):
            graph, duration, channels = re.fullmatch(r'LavfiSource\("(.*)", duration=([\d.]+)\)\.LavfiDecodeFromPCM\(channels=(\d+)\)', script).groups()
            return core.lavfi.DecodeFromPCM(core.lavfi.Source(graph, duration=float(duration)), channels=int(channels))

        def decode(self, name, script, channels):
            return np.frombuffer(heard(self.node(script)), "<f4").reshape(-1, channels)

        def jumps(self, name, threads):
            script = self.mix(name)[1]
            return with_threads(threads, lambda: sound_jumps(lambda: self.node(script)))

    (ROOT / "tests/out").mkdir(exist_ok=True)
    b = Bursts(ROOT / "tests/out", REF, None, None, None)
    cases = {k: lambda k=k, t=t: t("vs_" + k) for k, t in b.cases().items() if "err" not in k and k != "burst_jumps"}
    return {**cases, **{f"burst_jumps_{t}": lambda t=t: b.jumps(f"vs_jumps_{t}", t) for t in (24, 3)}}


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
        return jumps(graph, make=lambda: down(core.lavfi.FilterVk(up(src(n=400)), graph, preroll=2 if "bwdif" in graph else -1)))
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
    "sparse_4": lambda: sparse(4),
    "sparse_12": lambda: sparse(12),
    "jumps_gblur": lambda: jumps("gblur"),
    "jumps_yadif": lambda: jumps("yadif=1", preroll=2),
    "jumps_tmix": lambda: jumps("tmix=5", preroll=5),
    "jumps_fps": lambda: jumps("fps=50", preroll=2),
    "jumps_hqdn3d": lambda: jumps("hqdn3d", preroll=-1),
    "jumps_cache_1": lambda: jumps("tmix=5", cache=1, preroll=5),
    "jumps_short_end": lambda: jumps("trim=end_frame=300", frames=400, preroll=2),
    "jumps_shifted": lambda: jumps("setpts=PTS+100", frames=400, preroll=2),
    "error_graph": lambda: error(lambda: core.lavfi.Filter(src(), "nosuchfilter"), "nosuchfilter"),
    "error_length": lambda: error(lambda: core.lavfi.Source("testsrc2"), "needs its length"),
    "error_unused": lambda: error(lambda: core.lavfi.Filter([src(), src()], "hflip"), "does not use clip 1"),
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
    "vkcpu_sound": both_vulkan,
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
    TESTS.update(SOUND_TESTS)
    TESTS.update(burst_tests())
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
