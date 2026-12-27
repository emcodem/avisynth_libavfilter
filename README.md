# avslavfi: FFmpeg filter graphs in AviSynth+ and VapourSynth

Runs any FFmpeg filter chain from an AviSynth+ script. Video, audio, and Vulkan filters
that share their frames on the GPU with mvtools. The same DLL is a [VapourSynth](#vapoursynth) plugin.

```
LoadPlugin("...\avslavfi.dll")            # the avs_*.dll files have to be in the same folder

LavfiSource("testsrc2=s=1920x1080:r=25", frames=500)     # no input
clip.Lavfi("hqdn3d,unsharp")                             # one input
Lavfi(a, b, "[0:v][1:v]overlay=10:20")                   # several inputs
clip.Lavfi("loudnorm=I=-23,aresample=48000")             # sound; the picture passes through
clip.Lavfi("showwaves=s=1280x200:r=25")                  # sound in, picture out
clip.Lavfi("[0:v]hqdn3d[v];[0:a]volume=0.5[a]")          # both
r = clip.Lavfi("split[a][b];[a]hflip[c];[b]vflip[d]")    # several outputs: an array, r[0] and r[1]

clip.LavfiVk("bwdif_vulkan=1").CudaDownload()            # Vulkan filters, GPU token frames of mvtools
```

| Function | |
|---|---|
| `Lavfi(clip c, ..., string graph, int frames, bool count, int preroll, int cache, int threads, float duration, string log)` | |
| `LavfiSource(string graph, int frames, bool count, int cache, int threads, float duration, string log)` | |
| `LavfiVk(...)`, `LavfiVkSource(...)` | the same arguments; the graph works on Vulkan frames |
| `LavfiDecodeFromPCM(clip c, int channels)` | decodes data in PCM sound, see below |
| `LavfiVersion()` | versions of the plugin and of FFmpeg, as a string |

**Inputs.** `[0:v]`, `[0:a]`, `[1:v]`, ... are picture and sound of the clips in order, as in ffmpeg.exe. Open inputs
without such a label take the remaining clips in order.

**Outputs.** The first video output and the first audio output make the first clip, the second ones the second clip and
so on. What a graph does not make passes through from the first input clip; a single picture or sound is given to
every clip. More than one clip comes as an array. Each output runs a graph of its own with the filters it needs, so
filters that two outputs share run twice.

**Length.** The output has the duration of the first clip, at the frame rate or sample rate the graph reports. If the
graph ends earlier, its last frame is repeated, or silence follows; a longer end (`aecho`, `adelay`) is cut. After filters that change the length in other ways (`select`, `trim`, `concat`,
...) and for sources it has to be given: `frames=N`, `duration=seconds`, or `count=true`, which runs the graph once to its end when the
script is opened.

**Seeking.** Frames that are asked for in order go through one graph, as in FFmpeg. A graph only runs forwards; the last `cache`
(16) output frames and the last 10 s of sound are kept. A jump back behind them, or ahead by more than that, makes a new graph
that starts at the wanted frame, as FFmpeg's player does when you seek.

- The filters then know nothing of the frames before: right after a jump `yadif`, `tmix`, `hqdn3d`, `loudnorm`, ... give a
  slightly different result than in a run from the start. `Lavfi(...).Trim(10000, 0)` is such a jump, `Trim` before `Lavfi` is not.
- `preroll=N` feeds the N frames before the wanted one first and throws their result away. Useful: 0 for `scale` or `volume`,
  2 for `yadif` and `bwdif`, 5 for `tmix=5`, more for a long memory (`hqdn3d`, `highpass`, `loudnorm`). It costs N frames per
  jump, and nothing in a run from the start. Sound counts in frames of the clip too, without a picture 25 per second.
- `preroll=-1` runs from frame 0 after every jump: exactly the result of a run from the start, but slow. For what counts frames
  (`fade`, expressions with `n`, `drawtext` with `%{n}`), and for scripts that jump while encoding (`Reverse()`).
- Filters that change the timing (`trim`, `setpts`, `select`, `concat`, `atempo`, ...; `src/core/timing.cpp`) always run from
  frame 0. Better use AviSynth's own `Trim`, `AssumeFPS`, `SelectEvery`, `TimeStretch`.

Encoding from start to end never restarts.

**Formats.** All AviSynth+ formats except float YUV, and a few 12 / 14 bit formats with alpha. The output keeps the
format the graph ends with, converted to the nearest AviSynth+ format if there is none.

**Frame properties.** Colour, field order and pixel aspect ratio go in and out (the colour description of frame 0
counts for the whole clip). The other properties of the source frame are kept. What filters measure comes out as
string properties: `lavfi.signalstats.YAVG` is `lavfi_signalstats_YAVG`.

**Interlaced video.** `_FieldBased` 1 (bottom field first) or 2 (top field first) counts first. A clip without the
property is interlaced if it has a parity (`AssumeTFF()`, `AssumeBFF()`). With `_FieldBased=0`, which most sources set
for frames not marked as interlaced, the frames stay progressive: `separatefields` follows the parity, but `yadif` and
`bwdif` assume top field first and `fieldorder` does nothing. For such clips set the property:
`propSet("_FieldBased", 1)`.

After `separatefields` the clip is field-based, after `weave` or a deinterlacer frame-based; `GetParity` follows filters like
`setfield`. FFmpeg's `weave` puts the first field on top whatever the clip says: for bottom field first write
`weave=first_field=bottom`.

**Audio** goes in as 8, 16, 32 bit integer or float (24 bit as 32), comes out as 16, 32 bit, float or 8 bit, with its
speaker mask. The newest 10 s of the output are kept. A filter can change the sample rate: `loudnorm` gives 192 kHz
unless `aresample=48000` follows it.

**Measuring.** `log="file"` writes one line per request with the time of each part; [PREFETCH.md](PREFETCH.md) explains it.

## Coded sound in PCM

```
r = LavfiSource("amovie='D\:/clips/test.mxf':s='a\:2+a\:3'[a][b]", duration=60)    # two mono tracks
MergeChannels(r[0], r[1]).LavfiDecodeFromPCM(channels=6)
```

`LavfiDecodeFromPCM` decodes data bursts (IEC 61937, SMPTE ST 337) in stereo PCM. Nothing has to be set: every burst says by itself
what it is and whether it has 16, 20 or 24 bit words, in PCM of 16, 24 or 32 bit. The stream may change at any place
between kinds of bursts and normal PCM.

- The sound must arrive unchanged, as integers: no volume, no resampling, no float.
- The output is float, at the sample rate of the PCM, with `channels` (8) channels; the ones a part does not have are
  silent. Normal PCM is copied to the first two. The channel order is that of FFmpeg's decoder.
- A burst sounds from where it is in the PCM. Unknown data and damaged bursts are silent, also the rest of a burst that has
  lost its start or its end at a cut. A few loud samples can remain there, and a burst whose damage FFmpeg's decoder does
  not notice can still be noise. The rest is recognised only if a whole burst follows.
- The source is read along with the requests, about one burst ahead. Jumps are fast and give the same samples as a run
  from the start.
- Data types: the table at the top of `src/core/decode.cpp`. A new one is a line there if FFmpeg has a decoder.

## Vulkan

```
clip.CudaUpload().LavfiVk("bwdif_vulkan=1,avgblur_vulkan").CudaDownload()   # stays on the GPU between the filters
clip.LavfiVk("hflip_vulkan,hwdownload,format=yuv420p")                      # without mvtools
clip.Lavfi("hwupload,hflip_vulkan,hwdownload,format=yuv420p")               # the same
```

`LavfiVk` takes normal frames and the GPU token frames of mvtools (`CudaUpload()`, `CudaDeGrain`, ...). It gives token
frames, or normal ones if the graph ends with `hwdownload,format=...`.

- Token frames need mvtools2.dll or cudafilters.dll loaded in the script, from an mvtools whose `mvtools_gpu.dll` has the
  public GPU interface (`mvgpu_frames.h`) in exactly version 0.2. With another one `LavfiVk` gives an error, unless the
  graph ends with `hwdownload`. The plugin uses the GPU that mvtools has chosen.
- Token frames of an mvtools without this interface (such as the release of 2026-12-24), or with another version of it,
  are refused with an error. Use the right mvtools, or put `CudaDownload()` in front.
- They hold all planar formats that FFmpeg's Vulkan has here: Y and RGB with 8 to 16 bit or 32 bit float, YUV 4:2:0, 4:2:2
  and 4:4:4 with 8 to 16 bit, YUV and RGB also with alpha. Not packed ones (RGB24, RGB32, YUY2): convert the clip before,
  or at the end of the graph, e.g. `libplacebo=format=yuv420p` (`scale_vulkan` converts from RGB only).
- mvtools' own filters take Y and YUV with 8 to 16 bit; `CudaUpload()` and `CudaDownload()` take every format.
- FFmpeg does not convert Vulkan frames by itself: the clips of `overlay_vulkan` and the like need the same format,
  `_Matrix` and `_ColorRange`.
- `cache` is 6 frames here. mvtools keeps the token frames in its own cache; what it drops is made again.
- FFmpeg N-130772: `gblur_vulkan` gives a wrong picture now and then when the GPU is busy, and with gray always, in
  ffmpeg.exe too. `avgblur_vulkan` does not show this.

## VapourSynth

```
core.std.LoadPlugin(r"...\avslavfi.dll")

core.lavfi.Source("testsrc2=s=1920x1080:r=25", frames=500)
core.lavfi.Filter(clip, "hqdn3d,unsharp")
core.lavfi.Filter([a, b], "[0:v][1:v]overlay=10:20")
c, d = core.lavfi.Filter(clip, "split[a][b];[a]hflip[c];[b]vflip[d]")
sound = core.lavfi.Filter(audio=sound, graph="loudnorm=I=-23,aresample=48000")
r = core.lavfi.Filter(clip, "[0:v]hqdn3d[v];[0:a]volume=0.5[a]", audio=sound)   # r["clip"], r["audio"]

core.lavfi.FilterVk(clip.std.GPUUpload(), "bwdif_vulkan=1").std.GPUDownload()   # Vulkan filters on GPU frames, R82
```

Tested with R81 and R82. Arguments, seeking and length are as described above; `Filter` is `Lavfi`, `Source` is `LavfiSource`,
`Version` is `LavfiVersion`. `FilterVk` and `SourceVk` take the same arguments; the default of `cache` is 6.

- **Sound** has nodes of its own in VapourSynth. `audio` takes one or several: `audio[i]` is `[i:a]` in the graph. Without
  pictures `clips` can be left out. A graph that gives picture and sound returns a dict with `clip` and `audio`, otherwise the
  result is a node or a list. What a graph does not make is not returned.
  - 16 bit goes in as 16 bit, 17 to 32 bit as 32 bit, float as float; the output is 16 bit, 32 bit or float. At most 25 channels
    come out.
  - `frames` with sound means so many frames of the picture; without a picture use `duration`.
  - `sound.lavfi.Filter(...)` does not work, because the first argument is `clips`: write `core.lavfi.Filter(audio=sound, ...)`.
  - `core.lavfi.DecodeFromPCM(sound, channels=8)` is `LavfiDecodeFromPCM`, with 1 to 25 channels.
- **GPU frames** (`FilterVk`, `SourceVk`): the graph works on Vulkan frames. GPU clips stay on the GPU, CPU clips are
  uploaded, both kinds can be mixed. An output that ends as Vulkan frames is a GPU clip (`gpu_resident`), one that ends with
  `hwdownload,format=...` a CPU clip. Example: [samples/14_vapoursynth_gpu.vpy](samples/14_vapoursynth_gpu.vpy).
  - GPU clips need R82 with API 4.3. With other versions `FilterVk` takes and gives CPU clips only: end the graph with
    `hwdownload,format=...`.
  - Formats: Gray, YUV 4:2:0, 4:2:2, 4:4:4 and RGB, as far as FFmpeg has Vulkan frames of them (not 9 bit, 4:1:1, 4:1:0,
    4:4:0). Frames that end as nv12, p010 or rgba need `libplacebo=format=yuv420p` or `hwdownload,format=...` at the end.
  - `Filter` runs Vulkan filters between `hwupload` and `hwdownload,format=...`, as before.
- Formats: Gray, YUV (4:2:0, 4:2:2, 4:4:4, with 8 bit also 4:1:1, 4:1:0, 4:4:0) and RGB with 8 to 16 bit, Gray and RGB in 32 bit
  float. Not float YUV, nor half float. Alpha is dropped.
- Clips have to keep one format and size.
- Fields: `_FieldBased` and `_Field` go in and out, as with `std.SeparateFields`. `weave` needs `first_field=bottom` for
  bottom field first here too.
- Every filter runs at the same time as those before and after it, so four filters in four `Filter` calls are faster than in
  one graph.

`<python with VapourSynth> tests\vs_tests.py` compares it with ffmpeg.exe.

## Build and test

`build.cmd` (Visual Studio Build Tools, headers of the Vulkan SDK) downloads the newest GPL build of FFmpeg master and makes `build\bin`.
`build.cmd -DFFMPEG_ROOT=<folder>` uses another shared build. For a newer FFmpeg delete `deps` and build again.

The build gives the FFmpeg DLLs names of their own (`avs_avfilter-12.dll`, ...; `tools/private_dlls.cpp`). Otherwise a
program that has loaded another `avfilter-12.dll` would give the plugin that one. `python tests\dll_clash.py <folder with
another FFmpeg>` checks this.

`python tests\run_tests.py` compares the output with ffmpeg.exe frame by frame. It needs an ffmpeg.exe with AviSynth
support in PATH, and for the token frames the folder `MVTOOLS_DIR` with mvtools plugins that have the public GPU interface. `python tests\scrub.py` measures the time per jump.

The FFmpeg build is GPL v3: binaries distributed together with it have to follow that license.
