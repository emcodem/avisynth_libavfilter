# To do

## Interlacing: what is left

`python tests\field_order.py` compares with AviSynth's own filters, `tests\field_state.py` (run in `tests\out`) prints
the state of clip and frames. Tests: `field_*`.

- `AssumeBFF().SeparateFields().Lavfi("weave")` (VapourSynth: the same) gives wrong pictures. FFmpeg's `weave` and `doubleweave` do not look at the
  frames, only at their option: `weave=first_field=bottom` is right. The plugin does not change the user's graph.
- `AssumeBFF()` on a clip with `_FieldBased=0`: `yadif`, `bwdif` take it as TFF, they need `_FieldBased=1`. FFMS2 and
  BestSource mark every clip that is not TFF as BFF, progressive ones too, so the plugin cannot tell what the user meant.
- `GetParity` comes from frame 0 of the graph: wrong for later frames if the graph changes the order on the way, or drops
  single fields (`separatefields,select=...`), and for every second frame of `tinterlace=interlacex2`.
- `doubleweave`: FFmpeg reports the same field order for every frame, so `_FieldBased` is wrong for every second one
  (`GetParity` is right).

## Not tested yet

- AvsPmod: reload scripts with Vulkan frames, several scripts in one program. (The user has opened `10_scope.avs` there;
  no problem was reported, but this was not tested on purpose.)
- `LavfiVk` with Prefetch, except that sample 8 runs with it.

- `LavfiDecodeFromPCM` with a real stream at 29.97 fps (bursts of 1601.6 samples) or with real 20 bit words: tested with artificial ones only.

## Prefetch

- Skipped frames on an overloaded PC: `pf_sparse_12` (`SelectEvery(12, 1)`, two filters with a memory) gave wrong frames in about 1 of 100 runs
  on two cores with `Prefetch(24)`. A thread that starts very late asks for the first frame when the others are far ahead.
Chains overlap since 2026-12-26. Several graphs per filter: measured, put off. Measurements and plan: [PREFETCH.md](PREFETCH.md).

## Seeking

- When mvtools drops a GPU frame of `LavfiVk` and wants it again, that is a jump back, and the next request a jump ahead: filters
  with a memory start cold twice, also while encoding. Only when GPU memory is short. `preroll` helps; a second graph for such
  frames would be exact for the frames after.
- `overlay_vulkan` (N-130772) gives wrong times when the clips have different frame rates: runs from frame 0. Not reported.
- Live sources: not tested.

## Linux

Windows only so far. To do:

- FFmpeg: static in the plugin, as on Windows (BtbN has `linux64-gpl` images); its symbols must stay hidden (`-Bsymbolic`,
  `--exclude-libs ALL`).
- The FFmpeg of the system only as a build option (`FFMPEG_ROOT` / pkg-config), for packages of distributions. Its version
  cannot be guaranteed: pkg-config can ask for a minimum when building, the soname fixes the major version only, and
  filters, Vulkan and GPL parts depend on how the distribution built it. Then: check `avfilter_version()` when loading,
  with a clear error, and find out the lowest version that passes the tests.
- GPU memory: file descriptors (OPAQUE_FD) instead of Windows handles in `src/gpu/vulkan.cpp` and `src/gpu/mvtools.cpp`.
  An import takes the descriptor over. Check whether mvtools' device has `VK_KHR_external_memory_fd`.
- Finding the mvtools library (`src/gpu/mvtools.cpp`): `mvgpu_helper.hpp` does it with `dlopen` / `dladdr`; `read_mark` still asks
  Windows whether the library is loaded.
- CMake build without `build.cmd`; test hosts and paths in `tests`. The AviSynth side already uses the C interface and gcc.

## VapourSynth

Video and sound work since 2026-12-27, video on the CPU and with the GPU frames of R82 (`FilterVk`, `SourceVk`). Token
frames of mvtools are
not needed here: its bridge converts GPU frames of R82 itself. To do:

- GPU resets (`nvlddmkm` event 153, "device lost") when 8 threads make and drop Vulkan filters at the same time: fixed by a lock
  around the submissions (`src/gpu/vulkan.cpp`). FFmpeg leaves the locking to the driver where the device has
  `VK_KHR_internally_synchronized_queues`; NVIDIA 616.92 loses the device then. Whether the driver or FFmpeg is at fault is
  not known. Not reported to either. Try newer versions of both without the lock, but only on a test machine: a reset hits
  every program that uses the GPU.
- The memory of FFmpeg's own Vulkan frames is not declared to VapourSynth, only the imported memory is.
- A new VapourSynth API version needs a new build with its `VSVulkan4.h`: the plugin uses GPU frames with API 4.3 only.
- Sound: the properties of the input's sound frames are not passed on. Only what filters measure comes out as properties.
- Not tested: versions before R81, Linux, scripts with `FrameEval` that make filters while running.

## GPU token frames of mvtools

- Only the public interface is supported, now in exactly version 0.3, the first in a release of mvtools (2026-12-28). For the next one
  replace `third_party/mvtools` by the files of that version, adapt `src/gpu/mvtools.cpp` where needed, and
  change the number in README.md. The error texts take it from the header. From 1.0 on newer libraries work too.

## Scope sample (`samples/LavfiScope.avsi`)

UHD 50p HLG: 75 fps with the Vulkan shader on the 4060 box, 66 with `gpu=false` (PREFETCH.md). The minimum, maximum and average
of the planes, by AviSynth on the CPU, cost the shader version 18 fps.

## Later

- FFmpeg N-130772 crashes in `libplacebo` with 4:1:1 input (`ffmpeg -vf hwupload,libplacebo`, also without the plugin):
  report it. `samples/LavfiScope.avsi` converts to 4:2:2 before.
- `libplacebo` compiles its shaders again after every jump (about 180 ms) unless `shader_cache=<path prefix>` is set: the
  plugin could set it by itself.
- A run from start to end is slower than ffmpeg.exe (`hqdn3d`, 300 frames: 2.2 s against 1.3 s); cause unknown.
