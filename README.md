# avslavfi: FFmpeg filter graphs in AviSynth+ and VapourSynth

Runs any FFmpeg filter chain from an AviSynth+ script. Video, audio, and Vulkan filters
that share their frames on the GPU with mvtools. The same DLL is a [VapourSynth](#vapoursynth) plugin.

**Install:** load `avslavfi.dll` from the zip of a [release](https://github.com/emcodem/avisynth_libavfilter/releases). It is one file with
FFmpeg in it and does not touch an FFmpeg that is installed or that your program brings along. Windows, 64 bit; AviSynth+ 3.7.4 or newer,
or VapourSynth R81 or newer.

## Functions

| AviSynth+ | VapourSynth<br>`core.lavfi.` | What it does |
|---|---|---|
| [`Lavfi`](#lavfi) | `Filter` | runs an FFmpeg filter graph on one or several clips, picture and sound |
| [`LavfiSource`](#lavfisource) | `Source` | makes a clip from a graph without input: test pictures, tones, files |
| [`LavfiVk`](#lavfivk-and-lavfivksource) | `FilterVk` | like `Lavfi`, for FFmpeg's Vulkan filters: the frames stay on the GPU |
| [`LavfiVkSource`](#lavfivk-and-lavfivksource) | `SourceVk` | like `LavfiSource`, with the frames on the GPU |
| [`LavfiDecodeFromPCM`](#lavfidecodefrompcm) | `DecodeFromPCM` | decodes coded sound carried in stereo PCM (IEC 61937, SMPTE ST 337) |
| [`LavfiVersion`](#lavfiversion) | `Version` | the versions of the plugin and of FFmpeg |

The graph is written as for ffmpeg.exe; FFmpeg's [list of filters](https://ffmpeg.org/ffmpeg-filters.html) describes what can stand in it.
More: [arguments](#arguments) · [how it behaves](#how-it-behaves) · [jumps, cache and preroll](docs/SEEKING.md) ·
[samples](#samples)

## Lavfi

```
Lavfi(clip c, ..., string graph, int frames, bool count, int preroll, int cache, int threads, float duration, string log)
```

Only the clips and `graph` are needed; all [arguments](#arguments) are explained below. The result is a clip, or an array of clips if the graph has several outputs.

```
LoadPlugin("...\avslavfi.dll")

clip.Lavfi("hqdn3d,unsharp")                             # one input
Lavfi(a, b, "[0:v][1:v]overlay=10:20")                   # several inputs
clip.Lavfi("loudnorm=I=-23,aresample=48000")             # sound; the picture passes through
clip.Lavfi("showwaves=s=1280x200:r=25")                  # sound in, picture out
clip.Lavfi("[0:v]hqdn3d[v];[0:a]volume=0.5[a]")          # both
r = clip.Lavfi("split[a][b];[a]hflip[c];[b]vflip[d]")    # several outputs: an array, r[0] and r[1]
```

## LavfiSource

```
LavfiSource(string graph, int frames, bool count, int cache, int threads, float duration, string log)
```

`graph` and one of `frames`, `duration` and `count=true` are needed, because a source has no length of its own.
All [arguments](#arguments) are explained below.

```
LavfiSource("testsrc2=s=1920x1080:r=25", frames=500)
LavfiSource("sine=f=1000:r=48000", duration=10)
```

## LavfiVk and LavfiVkSource

```
LavfiVk(clip c, ..., string graph, int frames, bool count, int preroll, int cache, int threads, float duration, string log)
LavfiVkSource(string graph, int frames, bool count, int cache, int threads, float duration, string log)
```

The same as `Lavfi` and `LavfiSource`, but the graph works on Vulkan frames. The [arguments](#arguments) are the same too, only
`cache` is 6 by default.

```
clip.LavfiVk("bwdif_vulkan=1").CudaDownload()               # GPU frames of mvtools
clip.LavfiVk("hflip_vulkan,hwdownload,format=yuv420p")      # without mvtools
```

What mvtools has to be, formats and limits: [Vulkan](#vulkan).

## LavfiDecodeFromPCM

```
LavfiDecodeFromPCM(clip c, int channels)
```

Decodes data bursts (IEC 61937, SMPTE ST 337) in stereo PCM; the picture passes through. `channels` (8) is the number of channels of the
output, 1 to 64. Nothing has to be set: every burst says by itself
what it is and whether it has 16, 20 or 24 bit words, in PCM of 16, 24 or 32 bit. The stream may change at any place
between kinds of bursts and normal PCM.

```
r = LavfiSource("amovie='D\:/clips/test.mxf':s='a\:2+a\:3'[a][b]", duration=60)    # two mono tracks
MergeChannels(r[0], r[1]).LavfiDecodeFromPCM(channels=6)
```

- The sound must arrive unchanged, as integers: no volume, no resampling, no float.
- The output is float, at the sample rate of the PCM, with `channels` channels; the ones a part does not have are
  silent. Normal PCM is copied to the first two. The channel order is that of FFmpeg's decoder.
- A burst sounds from where it is in the PCM. Unknown data and damaged bursts are silent, also the rest of a burst that has
  lost its start or its end at a cut. A few loud samples can remain there, and a burst whose damage FFmpeg's decoder does
  not notice can still be noise. The rest is recognised only if a whole burst follows.
- The source is read along with the requests, about one burst ahead. Jumps are fast and give the same samples as a run
  from the start.
- Data types: Dolby E, AC-3, E-AC-3, DTS, AAC, MPEG-1/2 audio (MP1, MP2, MP3). They stand in the table at the top of `src/core/decode.cpp`. A new one is a line there if FFmpeg has a decoder.

## LavfiVersion

`LavfiVersion()` gives a string with the versions of the plugin, FFmpeg and libavfilter, and the licence: `Subtitle(LavfiVersion())`.

## Arguments

These are the arguments of the four functions that run a graph: `Lavfi`, `LavfiVk`, `LavfiSource` and `LavfiVkSource` (in VapourSynth `Filter`,
`FilterVk`, `Source` and `SourceVk`). `LavfiDecodeFromPCM` has only [`channels`](#lavfidecodefrompcm), `LavfiVersion` has none.

| Argument | Functions | Default | Meaning |
|---|---|---|---|
| clips | `Lavfi`, `LavfiVk` | needed | one or several input clips, in front of `graph` |
| `graph` | all four | needed | the filter graph, as for ffmpeg.exe |
| `frames` | all four | as the first clip; sources have none | length of the output in frames. Give only one of `frames`, `duration` and `count`, see [Length](#length) |
| `duration` | all four | as the first clip; sources have none | length of the output in seconds |
| `count` | all four | false | true: runs the graph once to its end when the script is opened, to find the length. Sources need one of these three |
| `preroll` | `Lavfi`, `LavfiVk` | 0 | frames a filter sees before the wanted one after a jump; -1: all from frame 0. See [Jumps](#jumps) |
| `cache` | all four | 16; 6 for `LavfiVk`, `LavfiVkSource` | output frames that are kept, at least 1. Sound always keeps 10 s |
| `threads` | all four | 0 | threads that the filters of one graph may use; 0: as many as the CPU has, at most 16 |
| `log` | all four | none | a file that gets the time of every request, see [PREFETCH.md](PREFETCH.md) |

## How it behaves

### Inputs and outputs

`[0:v]`, `[0:a]`, `[1:v]`, ... are picture and sound of the clips in order, as in ffmpeg.exe. Open inputs
without such a label take the remaining clips in order.

The first video output and the first audio output make the first clip, the second ones the second clip and
so on. What a graph does not make passes through from the first input clip; a single picture or sound is given to
every clip. More than one clip comes as an array. Each output runs a graph of its own with the filters it needs, so
filters that two outputs share run twice.

### Length

The output has the duration of the first clip, at the frame rate or sample rate the graph reports. If the
graph ends earlier, its last frame is repeated, or silence follows; a longer end (`aecho`, `adelay`) is cut. After filters that change the length in other ways (`select`, `trim`, `concat`,
...) and for sources it has to be given: `frames=N`, `duration=seconds`, or `count=true`, which runs the graph once to its end when the
script is opened.

### Jumps

Playing or encoding from start to end is always exact. After a jump the filters start anew at the wanted frame, as in FFmpeg's
player, and do not know the frames before. `preroll=N` lets them see N frames first, `preroll=-1` everything from frame 0 (exact, but slow). The
last `cache` (16) frames and 10 s of sound are kept. **[Jumps, cache and preroll](docs/SEEKING.md)** explains it with a picture and a
table of useful values.

### Formats

All AviSynth+ formats except float YUV, and a few 12 / 14 bit formats with alpha. The output keeps the
format the graph ends with, converted to the nearest AviSynth+ format if there is none.

### Frame properties

Colour, field order and pixel aspect ratio go in and out (the colour description of frame 0
counts for the whole clip). The other properties of the source frame are kept. What filters measure comes out as
string properties: `lavfi.signalstats.YAVG` is `lavfi_signalstats_YAVG`.

### Interlaced video

`_FieldBased` 1 (bottom field first) or 2 (top field first) counts first. A clip without the
property is interlaced if it has a parity (`AssumeTFF()`, `AssumeBFF()`). With `_FieldBased=0`, which most sources set
for frames not marked as interlaced, the frames stay progressive: `separatefields` follows the parity, but `yadif` and
`bwdif` assume top field first and `fieldorder` does nothing. For such clips set the property:
`propSet("_FieldBased", 1)`.

After `separatefields` the clip is field-based, after `weave` or a deinterlacer frame-based; `GetParity` follows filters like
`setfield`. FFmpeg's `weave` puts the first field on top whatever the clip says: for bottom field first write
`weave=first_field=bottom`.

### Sound

Sound goes in as 8, 16, 32 bit integer or float (24 bit as 32), comes out as 16, 32 bit, float or 8 bit, with its
speaker mask. The newest 10 s of the output are kept. A filter can change the sample rate: `loudnorm` gives 192 kHz
unless `aresample=48000` follows it.

## Vulkan

```
clip.CudaUpload().LavfiVk("bwdif_vulkan=1,avgblur_vulkan").CudaDownload()   # stays on the GPU between the filters
clip.LavfiVk("hflip_vulkan,hwdownload,format=yuv420p")                      # without mvtools
clip.Lavfi("hwupload,hflip_vulkan,hwdownload,format=yuv420p")               # the same
```

`LavfiVk` takes normal frames and the GPU token frames of mvtools (`CudaUpload()`, `CudaDeGrain`, ...). It gives token
frames, or normal ones if the graph ends with `hwdownload,format=...`.

- Token frames need mvtools2.dll or cudafilters.dll loaded in the script, from an mvtools whose `mvtools_gpu.dll` has the
  public GPU interface (`mvgpu_frames.h`) in exactly version 0.3 (the first: [mvtools 2026-12-28](https://github.com/emcodem/mvtools/releases/tag/gpu-2026-12-28)). With another one `LavfiVk` gives an error, unless the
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

| Function | Is |
|---|---|
| `Filter(clips, graph, preroll, frames, count, cache, threads, duration, log, audio)` | [`Lavfi`](#lavfi) |
| `Source(graph, frames, count, cache, threads, duration, log)` | [`LavfiSource`](#lavfisource) |
| `FilterVk(...)`, `SourceVk(...)` | [`LavfiVk`, `LavfiVkSource`](#lavfivk-and-lavfivksource), the same [arguments](#arguments) as `Filter` and `Source` |
| `DecodeFromPCM(audio, channels)` | [`LavfiDecodeFromPCM`](#lavfidecodefrompcm) |
| `Version()` | [`LavfiVersion`](#lavfiversion) |

Tested with R81 and R82. The [arguments](#arguments), jumps and length are as described above. What is different:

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

## Samples

The scripts in [samples](samples) are in the zip of each release too and run from there: unpack it and open one in an editor with
preview such as AvsPmod. They make their own test picture and tone.

| Sample | Shows | Needs also |
|---|---|---|
| [01_video.avs](samples/01_video.avs) | CPU video filters (blur, colour, sharpening) next to the source |  |
| [02_seeking.avs](samples/02_seeking.avs) | what `preroll` does after a jump: a loudness meter with 0, 75 and -1 |  |
| [03_several_inputs.avs](samples/03_several_inputs.avs) | two clips into one graph: a moving picture in picture |  |
| [04_several_outputs.avs](samples/04_several_outputs.avs) | one graph with two outputs, which come as an array |  |
| [05_audio.avs](samples/05_audio.avs) | sound filters, and sound drawn as a waveform |  |
| [06_measure.avs](samples/06_measure.avs) | what a filter measures (`signalstats`) as frame properties |  |
| [07_vulkan.avs](samples/07_vulkan.avs) | Vulkan filters on normal frames, without mvtools | GPU with Vulkan |
| [08_vulkan_mvtools.avs](samples/08_vulkan_mvtools.avs) | mvtools denoising between FFmpeg's Vulkan filters, all on the GPU | mvtools |
| [09_vulkan_deinterlace.avs](samples/09_vulkan_deinterlace.avs) | deinterlacing on the GPU to double frame rate, `bwdif_vulkan` | mvtools |
| [10_scope.avs](samples/10_scope.avs) | a screen for checking video and sound: waveform, vectorscope, meters, Lissajous. The function behind it, `LavfiScope`, is in [LavfiScope.avsi](samples/LavfiScope.avsi), for your own scripts too | GPU with Vulkan, or `gpu=false` |
| [11_several_graphs.avs](samples/11_several_graphs.avs) | one slow filter faster on several cores: four graphs with `Prefetch` |  |
| [12_all_generators.avs](samples/12_all_generators.avs) | all FFmpeg filters that make a picture, as tiles in one UHD frame |  |
| [13_vapoursynth.vpy](samples/13_vapoursynth.vpy) | CPU filters in VapourSynth, with one and two inputs | VapourSynth |
| [14_vapoursynth_gpu.vpy](samples/14_vapoursynth_gpu.vpy) | Vulkan filters on VapourSynth's GPU frames, together with its own GPU blur | VapourSynth R82, GPU with Vulkan |

[load.avsi](samples/load.avsi) loads the plugins for the AviSynth samples (12 loads the plugin itself). There you can set a video of your own instead of the test
picture (`my_file`, for sample 10 `scope_file`; needs FFMS2 in `ffms2`) and the folder of the mvtools plugins (`mvtools`), which samples 08 and 09 need;
which mvtools: [Vulkan](#vulkan).

## Build and test

`build.cmd` makes `build\bin\avslavfi.dll`. It needs nothing installed: gcc with cmake ([WinLibs](https://winlibs.com)) and FFmpeg as static
libraries are downloaded into `deps`. Visual Studio cannot link these libraries.

`tools/ffmpeg/build.sh` makes the FFmpeg package, for a newer FFmpeg or other options (Linux with podman or docker, a few minutes). It uses
the build image of [BtbN](https://github.com/BtbN/FFmpeg-Builds), so all their filters are there. `build.cmd -DFFMPEG_ROOT=<folder>` builds with it.

`python tests\dll_clash.py <folder with another FFmpeg>` checks that another FFmpeg in the same program does not matter.

`python tests\run_tests.py` compares the output with ffmpeg.exe frame by frame. It needs the `ffmpeg.exe` of the same FFmpeg
(`REF_FFMPEG`, or in `deps\ffmpeg-src\bin`; BtbN has builds of every day), an ffmpeg.exe with AviSynth support in PATH, and for the token frames the folder `MVTOOLS_DIR` with mvtools plugins that have the public GPU interface; these folders can also stand in `tests\local.txt` as lines `NAME=value`. `python tests\scrub.py` measures the time per jump.

## Licence

GPL v3 or later, see [LICENSE](LICENSE). The FFmpeg in the DLL is built with GPL v3 parts such as x264 and x265; [FFMPEG.md](FFMPEG.md) says
which version it is and where all sources are. The headers in `third_party` keep the licences of their projects.
