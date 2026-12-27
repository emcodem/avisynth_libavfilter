# To do

## Interlacing: field order and field state are wrong in some cases

Found 2026-12-25. `python tests\field_order.py` compares with AviSynth's own filters, `tests\field_state.py` (run in
`tests\out`) prints the state of clip and frames.

| Case | Now |
|---|---|
| `AssumeTFF().Lavfi("separatefields")` | fields in swapped order |
| `AssumeBFF().SeparateFields().Lavfi("weave")` | wrong pictures (TFF is right) |
| after `separatefields` | clip is frame-based: AviSynth's `Weave()` stops with an error |
| after `weave` | clip is still field-based |
| after `setfield=bff` | `_FieldBased` is right, `GetParity` is still that of the input |
| `yadif`, `bwdif` on BFF clips without `_FieldBased=1` | probably deinterlaced as TFF (not checked with pictures) |

Causes, in `src/avs/plugin.cpp`:

- In (`describe`): only `_FieldBased` counts. `AssumeTFF()` / `AssumeBFF()` do not set it, and `IsParityKnown()` is false
  for every frame-based clip, so the fallback to `GetParity` never runs there.
- Out: `VideoInfo` and `GetParity` come from the source clip, not from the graph. FFmpeg marks the output of
  `separatefields` as progressive: it has to be recognised by the filter's name.

Plan:

1. `_FieldBased` 1 or 2 counts first. If it is 0 or missing, a clip with parity TFF goes in as TFF. BFF cannot be told
   from "never set": such clips go in as progressive, bottom field first; yadif and bwdif still need the property.
   Drawback: a progressive clip marked with `AssumeTFF()` then counts as interlaced.
2. Separated fields go in as top or bottom field, so that `weave` gets the order right.
3. After `separatefields` the clip is field-based with the right parity; after `weave` or a deinterlacer frame-based.
4. `GetParity` follows what the graph reports.
5. Every case of the table becomes a test in `tests\run_tests.py`.

Until then: `propSet("_FieldBased", 2)` for TFF, 1 for BFF, in front of `Lavfi`.

## Not tested yet

- AvsPmod: reload scripts with Vulkan frames, several scripts in one program. (The user has opened `10_scope.avs` there;
  no problem was reported, but this was not tested on purpose.)
- `LavfiVk` with Prefetch, except that sample 8 runs with it.

- `LavfiDecodeFromPCM` with a real stream at 29.97 fps (bursts of 1601.6 samples) or with real 20 bit words: tested with artificial ones only.

## Prefetch

Chains overlap since 2026-12-26. Several graphs per filter: measured, put off. Measurements and plan: [PREFETCH.md](PREFETCH.md).

## Seeking

- `waveform`, `vectorscope`, `drawtext`, `libplacebo` are not in the look-back table: the samples use `preroll=1`. Could be
  added, each with its test (`drawtext` not with `%{n}`; `signalstats` compares with the frame before).

## Linux

Windows only so far. To do:

- FFmpeg: ship our own build with private names, as on Windows (`--build-suffix`, or `patchelf` for sonames and needed
  libraries; found through an rpath of `$ORIGIN`). A library that is loaded already is reused by its soname there too.
- The FFmpeg of the system only as a build option (`FFMPEG_ROOT` / pkg-config), for packages of distributions. Its version
  cannot be guaranteed: pkg-config can ask for a minimum when building, the soname fixes the major version only, and
  filters, Vulkan and GPL parts depend on how the distribution built it. Then: check `avfilter_version()` when loading,
  with a clear error, and find out the lowest version that passes the tests.
- GPU memory: file descriptors (OPAQUE_FD) instead of Windows handles in `src/gpu/vulkan.cpp`. Check who closes them and
  whether mvtools takes them.
- Finding the mvtools library (`src/gpu/mvtools_gpu.cpp`): `dlopen` / `dladdr`.
- CMake build without `build.cmd`, `tools/private_dlls.cpp` and the MSVC options; test hosts and paths in `tests`.

## VapourSynth

Video on the CPU works since 2026-12-27. To do:

- Token frames of mvtools (its `mvtools_vsbridge` uses them under VapourSynth), then VapourSynth's own GPU frames (R82).
- Sound: audio nodes of their own, `LavfiDecodeFromPCM`.
- Separated fields: the property `_Field` is not used, only `_FieldBased`.
- Not tested: versions before R81, Linux, scripts with `FrameEval` that make filters while running.

## Scope sample (`samples/LavfiScope.avsi`)

UHD 50p HLG: 75 fps with the Vulkan shader on the 4060 box, 66 with `gpu=false` (PREFETCH.md). The minimum, maximum and average
of the planes, by AviSynth on the CPU, cost the shader version 18 fps.

## Later

- FFmpeg N-130772 crashes in `libplacebo` with 4:1:1 input (`ffmpeg -vf hwupload,libplacebo`, also without the plugin):
  report it. `samples/LavfiScope.avsi` converts to 4:2:2 before.
- `libplacebo` compiles its shaders again after every jump (about 180 ms) unless `shader_cache=<path prefix>` is set: the
  plugin could set it by itself.
- A run from start to end is slower than ffmpeg.exe (`hqdn3d`, 300 frames: 2.2 s against 1.3 s); cause unknown.
