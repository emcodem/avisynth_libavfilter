# FFmpeg filters under VapourSynth: vspipe -p 13_vapoursynth.vpy .   (or open it in an editor with preview)
import pathlib
import vapoursynth as vs

core = vs.core
if not hasattr(core, "lavfi"):
    core.std.LoadPlugin(str(pathlib.Path(__file__).resolve().parent.parent / "build/bin/avslavfi.dll"))

clip = core.lavfi.Source("testsrc2=s=960x540:r=25,format=yuv420p", frames=500)
blur = core.lavfi.Filter(clip, "gblur=sigma=6")
eq = core.lavfi.Filter(clip, "eq=contrast=1.3:saturation=1.6")
both = core.lavfi.Filter([clip, blur], "blend=all_mode=difference")
core.std.StackVertical([core.std.StackHorizontal([clip, blur]), core.std.StackHorizontal([eq, both])]).set_output()
