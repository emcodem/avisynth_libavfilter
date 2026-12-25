# avslavfi: FFmpeg filter graphs in AviSynth+

Runs any FFmpeg filter chain from an AviSynth+ script. State: video on the CPU. Planned: audio, several outputs,
Vulkan frames (shared with the GPU token frames of mvtools), VapourSynth.

```
LoadPlugin("...\avslavfi.dll")            # the FFmpeg DLLs have to be in the same folder

LavfiSource("testsrc2=s=1920x1080:r=25", frames=500)     # no input
clip.Lavfi("hqdn3d,unsharp")                             # one input
Lavfi(a, b, "[0:v][1:v]overlay=10:20")                   # several inputs
```

| Function | |
|---|---|
| `Lavfi(clip c, ..., string graph, int frames, bool count, int preroll, int cache, int threads)` | |
| `LavfiSource(string graph, int frames, bool count, int cache, int threads)` | |
| `LavfiVersion()` | versions of the plugin and of FFmpeg, as a string |

**Inputs.** `[0:v]`, `[1:v]`, ... are the clips in order, as in ffmpeg.exe. Open inputs without such a label take the
remaining clips in order.

**Length.** The output has the duration of the first clip, at the frame rate the graph reports. If the graph ends
earlier, its last frame is repeated. After filters that change the length in other ways (`select`, `trim`, `concat`,
...) and for sources it has to be given: `frames=N`, or `count=true`, which runs the graph once to its end when the
script is opened.

**Seeking.** A graph only runs forwards. The last `cache` (16) output frames are kept; any other jump needs a new graph
or the frames in between. A frame never depends on the order of the requests:

- The plugin knows for about 100 filters how far back they look (`src/core/lookback.cpp`: `gblur`, `scale`, `eq`,
  `yadif`, `overlay`, ...). If a graph has only such filters, it starts just before the wanted frame: jumps are fast.
- Otherwise (`hqdn3d`, a filter not in that list, an expression with the frame number `n`) it runs from frame 0, which
  can take long. `preroll=N` starts N frames before the wanted frame instead: use it for scrubbing. The pixels can
  then differ from a run from the start. `preroll=-1` always runs from frame 0.
- With filters that change the timing (`trim`, `setpts`, `select`, `concat`, ...) it always runs from frame 0.

Encoding from start to end never restarts.

**Formats.** All AviSynth+ formats except float YUV, and a few 12 / 14 bit formats with alpha. The output keeps the
format the graph ends with, converted to the nearest AviSynth+ format if there is none.

**Frame properties.** Colour, field order and pixel aspect ratio go in and out (the colour description of frame 0
counts for the whole clip). The other properties of the source frame are kept. What filters measure comes out as
string properties: `lavfi.signalstats.YAVG` is `lavfi_signalstats_YAVG`.

**Audio** of the first clip passes through unchanged.

## Build and test

`build.cmd` (Visual Studio Build Tools) downloads the newest GPL build of FFmpeg master and makes `build\bin`.
`build.cmd -DFFMPEG_ROOT=<folder>` uses another shared build. For a newer FFmpeg delete `deps` and build again.

`python tests\run_tests.py` compares the output with ffmpeg.exe frame by frame. It needs an ffmpeg.exe with AviSynth
support in PATH. `python tests\scrub.py` measures the time per jump.

The FFmpeg build is GPL v3: binaries distributed together with it have to follow that license.
