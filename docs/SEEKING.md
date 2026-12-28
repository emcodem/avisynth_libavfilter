# Jumps, cache and preroll

**In short:** playing or encoding from start to end is always exact. Only a jump raises a question: what should a filter know about
the frames before the place you jump to? `preroll` is your answer.

| You want | Use |
|---|---|
| to look around in a script, fast | nothing (`preroll=0`) |
| the right picture or sound soon after a jump | `preroll=N`, N = the frames the filter looks back |
| exactly the result of a run from the start | `preroll=-1` (slow far into a clip) |

## Why jumps are special

An FFmpeg filter chain is like a tape machine without a rewind button: frames go in on one side, come out on the other, and it
only runs forwards. Many filters remember what went through: a noise filter the last frames, a loudness meter everything.

```
frames in order      ... 97 98 99 100 101 102 ...    one chain, it has seen everything before
```

When a script asks for a frame that is not next, the plugin does one of three things:

| The script asks for | The plugin |
|---|---|
| a frame it still has (the last 16, or the last 10 s of sound) | gives that one, nothing is computed |
| a frame a little ahead (up to about 16 more; 10 s of sound) | runs on to it |
| anything else: **a jump** | makes a new, empty chain that starts there |

FFmpeg's own player does the same when you seek.

## preroll

A new chain knows nothing. `preroll=N` starts it N frames earlier and throws those N results away:

```
jump to frame 1000

preroll=0                                  [1000] 1001 1002 ...    the filter starts here, empty
preroll=3                  997  998  999   [1000] 1001 1002 ...    it has seen three frames
preroll=-1    0  1  2 ...  997  998  999   [1000] 1001 1002 ...    it has seen everything
                           (thrown away)
```

It costs N extra frames per jump, and nothing when a script runs from the start.

| Filter | preroll |
|---|---|
| `scale`, `eq`, `volume`, `pan`: only look at the current frame | 0 |
| `yadif`, `bwdif` | 2 |
| `tmix=frames=5` | 5 |
| `hqdn3d`, `highpass`, `acompressor`: the memory fades | about 25; more is closer |
| `loudnorm` | 100 or more |
| `fade`, `drawtext` with `%{n}`, `ebur128` integrated: count from the start | only -1 is right |

N counts frames of the clip, for sound too. Sound without a picture counts 25 per second.

## An example you can see

[samples/02_seeking.avs](../samples/02_seeking.avs) shows a loudness meter three times. The sound is loud for 20 s, then quiet. Right
after a jump to second 40:

![Three loudness meters after a jump](seeking.png)

- **M** (the last 0.4 s) and **S** (the last 3 s) are right with `preroll=75`, which is 3 s. With `preroll=0` they need that time first.
- **I** (everything since the start) is only right with `preroll=-1`: the others have never seen the loud part.

## Questions

**I step backwards and the values do not reset. Why?** Those frames are still in the cache, with the values they had when you came
by. After about 16 steps back, or sooner if you had just jumped there, the cache is used up, and each further step is a jump.
AviSynth keeps some frames too. `cache=N` changes the number.

**Does `Trim` count as a jump?** After the filter, yes: `Lavfi(...).Trim(10000, 0)` asks for frame 10000 first. Before the filter, no:
in `Trim(10000, 0).Lavfi(...)` the filter's clip begins there, and `preroll` cannot reach the frames that were cut off.

**What about scripts that jump while encoding?** `Reverse()`, or parts of a filtered clip in another order, are jumps in the
finished file. Use the right `preroll`, or -1. `SelectEvery(100)` after the filter is a jump each time as well.

**Does `Prefetch` cause jumps?** Normally not: its threads ask out of order, but the plugin puts that right. Only when a script skips many
frames (`SelectEvery(12)` after the filter) and the PC is overloaded, a request can come so late that it is a jump. `preroll=-1` rules it out.

**Is there an exception to "from start to end is exact"?** One: `LavfiVk` together with mvtools, when the GPU memory runs short. mvtools
then drops frames and asks for them again, which is a jump for the plugin.

**What about filters that change the timing?** After `trim`, `setpts`, `select`, `concat`, `atempo` and a few others the plugin cannot
know which input frame a jump needs. These always run from frame 0, whatever `preroll` says. AviSynth's own `Trim`, `AssumeFPS`,
`SelectEvery` and `TimeStretch` do not have this problem. The list is in [src/core/timing.cpp](../src/core/timing.cpp).
