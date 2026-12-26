"""Tests of LavfiDecodeFromPCM: data bursts in PCM (part of run_tests.py). Needs numpy.

Most streams are made by ffmpeg.exe. It has no encoder for data type 0x1C: those tests use FFmpeg's own sample
(https://fate-suite.ffmpeg.org/dolby_e/16-11), saved as tests/out/burst_sample_1c.raw, and are skipped without it.
"""
import subprocess
import numpy as np

SYNC = {16: (0xF872, 0x4E1F), 20: (0x6F872, 0x54E1F), 24: (0x96F872, 0xA54E1F)}
CLOSE = 1e-4  # the decoder of AC-3 fills in noise that depends on where it started: ffmpeg.exe differs from itself as much


class Tests:
    def __init__(self, out, ref, hear, error, plugin):
        self.out, self.ref, self.hear, self.error, self.plugin = out, ref, hear, error, plugin
        self.sample = out / "burst_sample_1c.raw"

    # ---- streams: arrays of left and right words
    def coded(self, name, codec, seconds=4):
        f = self.out / f"{name}_{codec}.raw"
        cmd = [self.ref, "-v", "error", "-y", "-f", "lavfi", "-i", "sine=f=440:r=48000,aformat=channel_layouts=stereo", "-t", str(seconds)]
        if codec == "aac":  # (needs its headers)
            subprocess.run(cmd + ["-c:a", "aac", "-f", "adts", str(f) + ".aac"], check=True)
            cmd = [self.ref, "-v", "error", "-y", "-i", str(f) + ".aac"]
        how = ["-c:a", "copy" if codec == "aac" else codec] + (["-strict", "-2"] if codec == "dca" else [])
        subprocess.run(cmd + how + ["-f", "spdif", str(f)], check=True)
        return np.fromfile(f, "<u2").reshape(-1, 2)

    def coded_1c(self):
        x = np.fromfile(self.sample, "<u2").reshape(-1, 2)
        return x[np.nonzero((x[:, 0] == SYNC[16][0]) & (x[:, 1] == SYNC[16][1]))[0][0]:]

    def want(self, name, demuxer, stream, rate=48000):
        f = self.out / f"{name}_ref.raw"
        stream.astype("<u2").tofile(f)
        p = subprocess.run([self.ref, "-v", "error", "-f", demuxer, "-i", str(f), "-af", f"aresample={rate}", "-c:a", "pcm_f32le", "-f", "f32le", "-"],
                           capture_output=True)
        return np.frombuffer(p.stdout, "<f4")

    def clip(self, name, stream, bits=16, rate=48000):
        """bits: of the container; the words are at its top"""
        f = self.out / f"{name}_{bits}.raw"
        b = (stream.astype("<u4") if bits == 32 else stream.astype("<u4") << (32 - bits)).view("u1").reshape(-1, 4)
        b[:, 4 - bits // 8:].tofile(f)
        path = str(f).replace("\\", "/").replace(":", "\\:")
        return (f"LavfiSource(\"amovie='{path}':f=s{bits}le:format_opts='sample_rate={rate}\\:ch_layout=stereo'\", "
                f"duration={len(stream) / rate:.7f})")

    def decode(self, name, script, channels):
        return np.frombuffer(self.hear(name, script), "<f4").reshape(-1, channels)

    # ---- tests
    def codec(self, name, codec, rate=48000, close=0.0):
        x = self.coded(name, codec)
        got = self.decode(name, self.clip(name, x, rate=rate) + ".LavfiDecodeFromPCM(channels=2)", 2)
        return same(got, self.want(name, "spdif", x, rate).reshape(-1, 2), close, edge=300 if rate != 48000 else 0)

    def mix(self, name, bits=16):
        """normal sound, silence, bursts of several kinds, a lone burst and a cut one, all in one stream"""
        rng = np.random.default_rng(1)
        noise = lambda n: rng.integers(-9000, 9000, (n, 2)).astype("<i2").view("<u2")
        ac3, mp3 = self.coded(name, "ac3"), self.coded(name, "libmp3lame")
        parts = [("pcm", noise(70001)), ("spdif", ac3[:1536 * 60]), ("pcm", noise(5000)), ("spdif", mp3[:1152 * 90]),
                 ("pcm", np.zeros((9999, 2), "<u2")), ("spdif", ac3[:1536 * 20]), ("cut", ac3[700:1536]), ("spdif", ac3[1536:1536 * 30])]
        if self.sample.exists():
            x = self.coded_1c()
            parts += [("s337m", x[:1920 * 70]), ("pcm", noise(1920)), ("s337m", x[1920 * 70:1920 * 71])]
        parts.append(("pcm", noise(100000)))
        return parts, self.clip(name, np.concatenate([p for _, p in parts]), 16) + ".LavfiDecodeFromPCM(channels=6)"

    def changes(self, name):
        parts, script = self.mix(name)
        got = self.decode(name, script, 6)
        at = 0
        for i, (kind, p) in enumerate(parts):
            g, want = got[at:at + len(p)], np.zeros((len(p), 6), "f4")
            at += len(p)
            if kind == "pcm":
                want[:, :2] = p.view("<i2") / 32768
            elif kind != "cut":
                channels = 2 if kind == "spdif" else 6
                w = self.want(f"{name}_{i}", kind, p).reshape(-1, channels)[:len(p)]
                want[:len(w), :channels] = w
            # (at the end of a run ffmpeg.exe's resampler mirrors the sound, ours goes on with silence)
            r = same(g, want, CLOSE, edge=64 if kind == "s337m" else 0)
            if r:
                return f"part {i} ({kind}): {r}"

    def jumps(self, name):
        _, script = self.mix(name)
        full = self.decode(name + "_full", script, 6)
        at = [int(n) for n in np.random.default_rng(3).integers(0, len(full) // 1920 - 3, 40)]
        got = self.decode(name, f"a = {script}\nc = AudioDub(BlankClip(length={len(full) // 1920}, width=64, height=64, fps=25), a)\n"
                          + " + ".join(f"c.Trim({n}, -2)" for n in at), 6)
        return same(got, np.concatenate([full[n * 1920:(n + 2) * 1920] for n in at]), 0)

    def cuts(self, name):
        """bursts that have lost their start or their end, next to normal sound: silence instead of loud noise"""
        t = np.arange(20000) / 48000
        tone = np.repeat((8000 * np.sin(2 * np.pi * 1000 * t)).astype("<i2").view("<u2")[:, None], 2, 1)
        streams = [(self.coded(name, "mp2"), 1152, (100, 200))]
        if self.sample.exists():
            streams.append((self.coded_1c(), 1920, (300, 900, 1500)))
        for x, period, places in streams:
            for cut in places:
                data = x[period * 20 + cut:period * 24 + cut]
                got = self.decode(name, self.clip(name, np.concatenate([tone, data, tone])) + ".LavfiDecodeFromPCM(channels=6)", 6)
                start, end = len(tone), len(tone) + len(data)
                loud = [i for i in (*range(start, start + period - cut), *range(end - cut, end)) if np.abs(got[i]).max() > 0.7]
                if len(loud) > 4:
                    return f"cut at {cut} of {period}: {len(loud)} loud samples, the first at {loud[0] - start}"
                want = tone[:, :1].view("<i2") / 32768
                for part, w in ((got[:start - 64], want[:-64]), (got[end + period:], want[period:])):
                    if np.abs(part[:, :2] - w).max() > 1e-6:
                        return f"cut at {cut} of {period}: the normal sound is off"

    def word_sizes(self, name):
        """packed bits: 16, 20 and 24 bit words after each other in a 24 bit stream"""
        x = self.coded(name, "ac3")
        out = []
        for i, b in enumerate(x[:90 * 1536].reshape(90, -1)):
            bits = (16, 20, 24)[i // 30]
            data = to_bits(b[4:4 + b[3] // 16], 16)
            out.append(burst(bits, 1, int(b[3]), to_words(data, bits), 1536))
        got = self.decode(name, self.clip(name, np.concatenate(out), 24) + ".LavfiDecodeFromPCM(channels=2)", 2)
        return same(got, self.want(name, "spdif", x).reshape(-1, 2)[:len(got)], CLOSE)

    def word_sizes_1c(self, name, bits, container):
        """whole words: the sample, repacked. The same sound has to come out."""
        x = self.coded_1c()
        x = x[:len(x) // 1920 * 1920]
        y = np.concatenate([burst(bits, 0x1C, 3648 * bits, repack_1c(b[4:4 + 3644], bits), 1920) for b in x.reshape(-1, 3840)]) if bits > 16 else x.astype("u4") << 8
        got = self.decode(name, self.clip(name, y << (container - 24), container) + ".LavfiDecodeFromPCM(channels=6)", 6)
        return same(got, self.want(name, "s337m", x).reshape(-1, 6)[:len(got)], 0, edge=64)

    def uneven_1c(self, name):
        """bursts of 1601.6 samples, as at 29.97 fps: 1601 or 1602 apart, but the sound has to run evenly"""
        n, rate = 40, 40040  # (the frames are for 25 fps: at this rate they last that long)
        x = self.coded_1c()[:n * 1920]
        at = [-(-i * 8008 // 5) for i in range(n + 1)]
        frames = [repack_1c(x[i * 1920:(i + 1) * 1920].reshape(-1)[4:], 20) for i in range(n)]
        s = np.concatenate([burst(20, 0x1C, len(w) * 20, w, 1602)[:at[i + 1] - at[i]] for i, w in enumerate(frames)])
        got = self.decode(name, self.clip(name, s, 24, rate) + ".LavfiDecodeFromPCM(channels=6)", 6)
        raw = self.want(name, "s337m", x, 44800).reshape(-1, 6)
        t = np.arange(at[20], at[24])
        want, pos, cut = np.zeros((len(t), 6)), (t - 0.4) * 1792 / 1601.6, 0.97 * 1601.6 / 1792  # (0.4: the mean of the rounding)
        for k in range(-31, 33):
            i = np.floor(pos).astype(int) + k
            want += (np.sinc((pos - i) * cut) * cut * np.cos(np.pi * (pos - i) / 64) ** 2)[:, None] * raw[i]
        error = 20 * np.log10(np.sqrt(((got[t] - want) ** 2).mean() / (want ** 2).mean()))
        if not error < -90:
            return f"the error is only {-error:.0f} dB below the sound"

    def cases(self):
        c = {f"burst_{k}": (lambda n, a=a: self.codec(n, *a)) for k, a in {
            "ac3": ("ac3", 48000, CLOSE), "eac3": ("eac3", 192000, CLOSE), "dts": ("dca",), "aac": ("aac",), "mp3": ("libmp3lame",), "mp2": ("mp2",)}.items()}
        c["burst_changes"], c["burst_jumps"], c["burst_word_sizes"] = self.changes, self.jumps, self.word_sizes
        tone = 'BlankClip(length=50, width=64, height=64, fps=25, audio_rate=48000, {})'
        c["burst_cuts"] = self.cuts
        c["burst_err_channels"] = lambda n: self.error(n, tone.format("channels=1") + ".LavfiDecodeFromPCM()", "must have the 2 channels")
        c["burst_err_float"] = lambda n: self.error(n, tone.format('channels=2, sample_type="float"') + ".LavfiDecodeFromPCM()", "unchanged 16, 24 or 32 bit")
        if self.sample.exists():
            for bits, container in ((16, 24), (20, 24), (20, 32), (24, 24)):
                c[f"burst_1c_{bits}_in_{container}"] = lambda n, b=bits, k=container: self.word_sizes_1c(n, b, k)
            c["burst_1c_uneven"] = self.uneven_1c
        else:
            print(f"SKIPPED: the tests of data type 0x1C, no {self.sample} (see tests/bursts.py)")
        return c


def same(got, want, close, edge=0):
    if abs(len(got) - len(want)) > 1920 or not len(got):
        return f"{len(got)} samples, expected {len(want)}"
    n = min(len(got), len(want))
    e = np.abs(got[:n] - want[:n])[edge:n - edge].max(axis=1)
    if e.max() > close:
        return f"sample {int(np.argmax(e > close)) + edge} is off, by up to {e.max():.2g}"
    if not np.abs(got).max() > 0 and np.abs(want).max() > 0:
        return "silence"


def to_bits(words, bits):
    return "".join(f"{int(w):0{bits}b}" for w in words)


def to_words(data, bits):
    data += "0" * (-len(data) % bits)
    return [int(data[i:i + bits], 2) for i in range(0, len(data), bits)]


def burst(bits, number, length, words, period):
    """period samples of 24 bit PCM"""
    w = [*SYNC[bits], (number | (bits - 16) << 3) << (bits - 16), length, *words]
    return (np.array(w + [0] * (2 * period - len(w)), dtype="u4") << (24 - bits)).reshape(-1, 2)


CHANNELS_1C = [8] * 11 + [6] * 7 + [4] * 4 + [8] * 2


def repack_1c(w, bits):
    """a frame of data type 0x1C in 16 bit words, in larger ones: every part is filled up to whole words (libavcodec/dolby_e_parse.c)"""
    w = [int(x) for x in w]
    keyed, at = w[0] & 1, 1
    def key():
        nonlocal at
        at += keyed
        return w[at - 1] if keyed else 0
    def part(n, k):  # n words
        nonlocal at
        at += n
        return to_bits([x ^ k for x in w[at - n:at]], 16)
    k = key()
    size = (w[at] ^ k) >> 2 & 1023
    meta = part(size, k)
    at += 1  # (checksums: the decoder does not look at them)
    n = CHANNELS_1C[int(meta[14:20], 2)]
    first = 14 + 6 + 8 + 88
    sizes = [int(meta[first + 10 * i:first + 10 * i + 10], 2) for i in range(n)]
    ext = int(meta[first + 10 * n:first + 10 * n + 8], 2)
    larger = lambda words: (words * 16 + bits - 1) // bits
    meta = (meta[:4] + f"{larger(size):010b}" + meta[14:first] + "".join(f"{larger(s):010b}" for s in sizes) + "0" * 16 + meta[first + 10 * n + 16:])
    out = [{20: 0x0788E, 24: 0x07888E}[bits]] + to_words(meta, bits) + [0]
    for segment in range(2):
        for half in (sizes[:n // 2], sizes[n // 2:]):
            k = key()
            for s in half:
                out += to_words(part(s, k), bits)
            at += 1
            out.append(0)
        if not segment and ext:
            at += keyed + ext + 1
    return out
