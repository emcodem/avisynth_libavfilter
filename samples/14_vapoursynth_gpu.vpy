# Vulkan filters on the GPU frames of VapourSynth R82: vspipe -p 14_vapoursynth_gpu.vpy .
import pathlib
import vapoursynth as vs

core = vs.core
if not hasattr(core, "lavfi"):
    root = pathlib.Path(__file__).resolve().parent.parent  # of a release, or of the source after a build
    core.std.LoadPlugin(str(next(f for f in (root / "avslavfi.dll", root / "build/bin/avslavfi.dll") if f.exists())))

clip = core.lavfi.Source("testsrc2=s=1920x1080:r=25,format=yuv420p10", frames=500)
gpu = clip.std.GPUUpload()
blur = gpu.std.BoxBlur(hradius=20, vradius=20)
flip = core.lavfi.FilterVk(gpu, "hflip_vulkan")
both = core.lavfi.FilterVk([blur, flip], "[1:v]scale_vulkan=960:540[small];[0:v][small]overlay_vulkan=x=480:y=270")
both.std.GPUDownload().set_output()
