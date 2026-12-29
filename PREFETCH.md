# Prefetch

Goal: scripts with `Lavfi` use the whole machine under `Prefetch(n)`, with the same pictures as without it.

## How it works

- An engine (`src/core/engine.h`) runs one FFmpeg graph, forwards only, one call at a time. The last `cache` output frames
  are kept (16, `LavfiVk` 6). A request for an older one makes a new graph that starts at the wanted frame ([docs/SEEKING.md](docs/SEEKING.md)). So
  no request that is only out of order may look like a jump: that would be a cold start in the middle of an encode.
- Therefore input is fetched ahead only as far as there are threads (`Plan::wanted`): the filter before surely keeps that much.
  VapourSynth does not put requests in order; there the engine knows the open ones (`VideoEngine::expect`).
- `Prefetch(n)` works on up to 2n frames ahead (its third argument). Requests can arrive in any order.
- The filter is `MT_NICE_FILTER`; `VideoStream` in `src/avs/plugin.cpp` puts the requests in order. A request counts from its
  arrival. It fetches the input frames it probably needs (`Plan::wanted`), waits until no lower frame is waiting, runs the engine
  alone, and copies the picture after that. Sound has a plain lock.
- When requests have overlapped, frames nobody has asked for yet stay longer than `cache`: twice the largest number of
  requests at a time, at most 1 GB (256 MB on the GPU). A script that never asks for some frames (`SelectEven()` after
  `Lavfi`) uses that memory all the time.
- Graphs are made one at a time in the whole process (`LogCapture` in `engine.cpp`).

## Measuring

`log="file"` on any function of the plugin writes one line per request. The environment variable `AVSLAVFI_LOG=file` does
the same for every filter of the process, for scripts that hide their `Lavfi` calls in functions. Filters that name the
same file share it. An existing file is only overwritten if it is such a log.

`python tests\log_summary.py file.log` sums it up. Columns (times in microseconds):

| Column | |
|---|---|
| `filter` | number; the lines `# filter N:` say which graph, cache, threads and restart point |
| `kind` | `V` picture, `A` sound, `R` picture mvtools dropped and wants again |
| `n` | frame, or first sample |
| `thread`, `start` | who asked, and when |
| `fetch` | input frames, before it is the request's turn; with all filters before this one |
| `wait` | for its turn. (Until 2026-12-25 AviSynth's own lock came before `start` and was not visible) |
| `input` | input frames the guess had missed: should be near 0. On the GPU also the upload |
| `open` | making graphs |
| `graph` | the rest of the engine: FFmpeg's filters |
| `output` | copying to the AviSynth frame |
| `made`, `fed` | frames that came out of / went into the graph; 0 made: it was in the cache |
| `opens` | graphs made: restarts |

`python tests\prefetch.py` runs the cases below and prints time, CPU time, cores used, and the sums of each filter.
`--md5` compares the pictures instead. `--plugin` takes another build. Times need an idle machine. Restarts, extra frames
and the share of time a lock is held hardly depend on the load.

## Baseline before the work, 2026-12-26

4060 box (i5-13600K, 14 cores, idle), 200 frames 1080p, best of 3. "Now" is commit 11937ed. "Naive" only reports
`MT_NICE_FILTER` instead of `MT_SERIALIZED`. Starting the host takes 0.23 s of every time.

| Case (`tests\prefetch.py`) | none | now, 8 | now, 20 | naive, 8 | naive, 20 |
|---|---|---|---|---|---|
| `single`: gblur, 1 thread | 1.38 s | 1.39 | 1.53 | 1.61 | 1.67 |
| `single_mt`: gblur, 16 threads | 1.22 | 1.08 | 1.22 | 1.21 | 1.22 |
| `chain4`: 4 gblur, 1 thread each | 5.25 | 5.18 | 5.90 | 5.72 | 6.69 |
| `chain4_mt`: 4 gblur, 16 threads each | 4.65 | 4.98 | 4.91 | 4.69 | 4.90 |
| `chain4_temporal`: 4 hqdn3d | 6.71 | 6.63 | **65.10** | 9.05 | **56.97** |
| `avs_only`: slow AviSynth filters | 4.18 | 0.81 | 0.90 | 0.79 | 0.88 |
| `between_avs`: the same with a gblur in the middle | 4.75 | 3.91 | 3.98 | 3.77 | 3.75 |
| `between_avs_temporal`: with hqdn3d | 5.14 | 3.59 | 3.96 | 4.31 | 3.51 |
| `vulkan`: avgblur_vulkan, hwdownload | 1.23 | 1.36 | 1.35 | 1.41 | 1.31 |

1. **The lock**: the last `Lavfi` of a chain holds its lock 100% of the time, about 19 of 25 ms per frame waiting for
   input (`chain4`, 8). The script uses 1.0 cores. One `Lavfi` stops AviSynth's own filters too.
2. **Order**: requests come up to 40 frames out of order, the cache holds 16 (6). A frame that has dropped out means a new
   graph. If that has to start at frame 0, it is a disaster: `chain4_temporal` with 20 threads made 2988 frames for 200 in its
   last filter. `vulkan` made about 70 graphs. The numbers depend on chance and differ between runs.
3. **`MT_NICE_FILTER` alone** cures neither.
4. **Slice threads are a poor deal for gblur**: 16 threads take 3 times the CPU time (`chain4_mt` 15.3 s, `chain4` 5.2 s) and
   gain 11%.
5. The copy to the AviSynth frame is 0.2 to 0.5 ms, under the lock as well.

The naive variant gave the same pictures (`--md5` on the main PC: `copy`, `single`, `chain4`, `between_avs`, `vulkan` with 8 and
24). The other cases were not compared.

### Several graphs, tried with a script

K times `Lavfi` on `SelectEvery(K, i)`, joined with `Interleave`, `Prefetch(14)` (K = 1: without). Same pictures in every case.

| | K = 1 | 2 | 4 | 8 |
|---|---|---|---|---|
| gblur, 1 thread per graph | 1.41 s | 0.78 | 0.65 | 0.61 |
| gblur, 4 threads | 1.18 | 0.65 | 0.57 | 0.64 |
| gblur, 16 threads | 1.19 | 0.81 | 0.76 | 0.81 |
| avgblur_vulkan | 1.19 | 1.03 | 0.90 | 1.03 |

Four graphs give nearly everything. Each graph saw only every Kth frame: a filter that looks at one picture only does not
need its frames in a row, so a graph can jump ahead without being made again. A new graph costs 1 to 2 ms with these
filters (`libplacebo`: about 180 ms).

## After steps 1 and 2, 2026-12-26

Same machine and settings. No restart and no extra frame in any case.

| Case | none | before, 8 | after, 8 | before, 20 | after, 20 |
|---|---|---|---|---|---|
| `single` | 1.63 s | 1.39 | 1.24 | 1.53 | 1.34 |
| `single_mt` | 1.21 | 1.08 | 1.02 | 1.22 | 1.04 |
| `chain4` | 5.28 | 5.18 | 2.08 | 5.90 | 2.10 |
| `chain4_mt` | 4.69 | 4.98 | 2.55 | 4.91 | 2.54 |
| `chain4_temporal` | 6.79 | 6.63 | 1.79 | 65.10 | 1.81 |
| `between_avs` | 4.74 | 3.91 | 1.58 | 3.98 | 1.63 |
| `between_avs_temporal` | 5.15 | 3.59 | 1.72 | 3.96 | 1.80 |
| `vulkan` | 1.11 | 1.36 | 1.35 | 1.35 | 1.37 |

- Every filter of a chain is busy more than 95% of the time: only the pool can bring more.
- gblur itself gets slower when four run at once (5.9 to 9.4 ms per frame), hqdn3d does not. Cause not examined.
- 16 slice threads per graph are now slower than one (`chain4_mt` against `chain4`).
- `vulkan` is still slower with Prefetch than without: upload (0.3 to 1.0 ms) and graph (2.7 to 3.6 ms) take longer. Open.

## Is the pool worth it? 2026-12-26

`python tests\pool.py`: K graphs by script, as above, with the plugin after steps 1 and 2. 4060 box, `Prefetch(14)`, best of 2, frames
per second without the time of the source alone. The scope cases and `signalstats` are UHD, the rest 1080p.

| Case | 1 graph, auto threads | 1 x 1 thread | 2 x 1 | 4 x 1 | 4 x 4 | 8 x 1 |
|---|---|---|---|---|---|---|
| gblur | 395 | 324 | 732 | 953 | 980 | 725 |
| nlmeans | 1.4 | 0.7 | 1.2 | 1.6 | 2.3 | 1.8 |
| bilateral | **283** | 68 | 120 | 171 | 222 | 156 |
| sab | 15.4 | 15.5 | 30.1 | 49.2 | 48.9 | 53.8 |
| `chain4` | 86 | 108 | 124 | 110 | 107 | 98 |
| `between_avs` | 151 | 142 | 174 | 159 | 158 | 146 |
| signalstats | 32.7 | 7.4 | 15.3 | 32.8 | 63.0 | 66.3 |
| `LavfiScope(gpu=false)` | 16.8 | | 26.5 | 33.6 | | 28.9 |
| `LavfiScope(gpu=true)` | 66.6 | | 87.5 | 67.1 | | 41.2 |

- One filter alone gains up to 3.5 times (`sab`), whole scripts 15% (`chain4`, `between_avs`): the overlap of steps 1 and 2 has
  taken most of it already.
- An automatic pool would have to know when not to: `bilateral` loses with every split, the scope on the GPU with 8.
- The scope on the CPU doubles, but stays below 50 fps. On the GPU it is above that with one graph (made-up source; 46 fps
  was measured before with a real file, see TODO.md).
- Same pictures in every case that can be compared, also `waveform`, `vectorscope`, `signalstats` (`--md5`, 24 frames). The scope
  cannot be split by script for real use: `SelectEvery` changes the times, so its time code would be wrong.

**Result: no pool for now.** Who has one slow filter can split it in the script (`samples\11_several_graphs.avs`). The pool
comes back if a real script needs it, then as `graphs=N` set by the user, not automatic.

## Upload before the turn, and the scope, 2026-12-26

**All tables above were measured over ssh, where Windows 11 keeps a process on the E-cores**: too slow, by up to half. The
scripts now switch that off (`full_speed` in `tests\prefetch.py`). The pool again, 4060 box, `Prefetch(14)`, best of 2:

| fps | 1 graph, auto threads | 1 x 1 | 2 x 1 | 4 x 1 | 4 x 4 | 8 x 1 |
|---|---|---|---|---|---|---|
| gblur | 564 | 458 | 871 | 1125 | 1789 | 1029 |
| bilateral | 488 | 101 | 187 | 260 | 327 | 256 |
| `chain4` | 276 | 228 | 223 | 187 | 188 | 164 |
| `between_avs` | 321 | 280 | 310 | 272 | 251 | 234 |
| signalstats, UHD | 62 | 22 | 47 | 106 | 184 | 185 |

Whole scripts now lose with several graphs: the decision against the pool stands.

**Vulkan**: the upload (UHD 4:2:2 10 bit: 5 of 8 ms) was made during the turn. It is now made while fetching, one at a time per
input. `avgblur_vulkan`, 1080p, 1000 frames: 260 fps without Prefetch, with 8 threads 303 before and 359 now. That Prefetch made
it slower came mostly from the E-cores and does not show in this longer run. Each waiting request holds an uploaded frame: with
UHD 4:2:2 10 bit 33 MB of GPU memory per thread. `hwupload` in a `Lavfi` graph is not helped: use `LavfiVk`.

**`LavfiScope`** was one graph. Now picture, counting (`LavfiVk`) and drawing are filters of their own, with `Prefetch(4)` at the end.
UHD 50p DNxHR with sound, `samples\10_scope.avs`, 380 frames, start included:

| | before | now |
|---|---|---|
| as it is | 60 fps | 98 |
| with `Prefetch(4)` behind it | 74 | 97 |
| `gpu=false` | 23 | 24 |
| the file alone | 141 | |

**`gpu=false`** was still one graph then: only the drawing of the sound overlapped. Split too, same pictures, `tests\scope_speed.py`,
300 frames, start included:

| CPU scope, 4060 box | fps |
|---|---|
| one graph | 24 |
| numbers + picture, waveform, vectorscope, drawing | 34 |
| the picture apart from the numbers | 36 |
| **numbers + picture in two graphs, even and odd frames (`Interleave`)** | **46** |
| the same with three or four graphs | 46-47 |
| vectorscope in two graphs too | 45 |
| one conversion shared by waveform and vectorscope | 47 |

`signalstats` takes 26 ms per frame of the real file (16 with the made-up source above). With two graphs it is 35 each: the
CPU is full, more overlap brings nothing. 6 or 8 threads are not faster than 4.

**Later that day: no `signalstats`, and a simpler script.** The seven numbers now come from AviSynth (`YPlaneMin`, `AverageLuma`, ...
in one `ScriptClip`) with and without GPU, and there are no even and odd graphs any more. Same runs, `Prefetch(4)`:

| fps | before | numbers left out | now |
|---|---|---|---|
| `gpu=true` | 93 | 93 | 75 |
| `gpu=false` | 45 | 68 | 66 |

The GPU version pays for it: its shader counted the numbers for nothing, but needed its own font. Drawing the numbers with `Subtitle`
instead of `Text` cost much more (56 and 49 fps): it renders the whole picture.

More than 4 threads were slower, over ssh (6 threads: 49 fps, 4: 58). `python tests\scope_speed.py file` measures it.

## Strategy

(The pool in this section is not built, see above. The table of look-backs it builds on was removed on 2026-12-27.)

**What is allowed comes from knowledge, how much is used comes from measuring.** A wrong guess about speed costs time; a wrong
guess about look-back gives wrong pictures.

| Class | Known by | Prefetch |
|---|---|---|
| A: looks at the current picture only | table in `lookback.cpp`, look-back 0 | pool of graphs, any graph takes any frame |
| B: short known look-back (`yadif`, `tmix`, ...) | same table, look-back > 0 | pool, each graph gets a block of consecutive frames, so that the look-back is paid once per block |
| C: everything else (`hqdn3d`, unknown filters, expressions with `n`, `setpts`, `select`, ...) | default | one graph, strictly in order, never restarted by Prefetch; gains by overlapping with the filters before and after it |

- **Probing cannot put a chain into A or B.** Comparing a graph that starts late with one from frame 0 can prove a dependence,
  never its absence: hqdn3d on a still picture, or a scene detector without a cut, look independent. It also costs time at
  every opening of a script. It is the right tool for us, to extend the table (`tests\run_tests.py` checks each entry so).
- **Measuring at run time decides the size of the pool**: time per frame, how often requests wait for a graph.
- **Graphs are made when requests first overlap, then kept.** The plugin cannot see whether a script has a `Prefetch`; making
  them on opening would cost memory in every script without one. If a first graph took long to make (`libplacebo`), the others can be
  made in the background at that moment.
- **`preroll=N` alone does not switch the pool on**: the user has accepted differences after jumps, but a run from start to end
  is exact today, and would no longer be.

Parameter for the user: `graphs`. Not given: automatic by class. `graphs=1`: one graph. `graphs=N`: at most N; for class C only
together with `preroll=M`, meaning "M frames before are enough" (`LavfiScope` would use this).

## Plan

- [x] 1. In order, for every class: `MT_NICE_FILTER`; requests register on arrival and the lowest one goes first; a frame made
      but not asked for yet stays longer than `cache`, up to a limit. Ends the restarts.
- [x] 2. Overlap, for every class: input frames fetched before the lock, output copied after it. The engine guesses the input
      frames from the rates and from how far the inputs ran ahead; `feed()` still fetches what is missing.
- [ ] 3. (Put off, see "Is the pool worth it?") Pool for class A, jumps ahead inside a graph. To check: every filter of the table with jumping times, against a run
      from the start.
- [ ] 4. (Put off) Pool for class B with blocks. `graphs`, and class C with `preroll`.
- [ ] 5. (Put off) Threads per graph: fewer when several graphs run.
- [x] 6. Vulkan: upload before the turn.

Done when, at any thread count: no restarts in a run from start to end, `extra` is 0, same pictures; `chain4_temporal` is limited by
its slowest filter (about 2 s instead of 65); `between_avs` comes near its `Lavfi` alone (1.4 s), with the pool near `avs_only`.
