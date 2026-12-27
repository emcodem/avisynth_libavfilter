# Loaded by all samples: plugins and the test clip.
global my_file = ""      # your own video, e.g. "D:\clips\test.mp4"; empty: a moving test picture with a tone
global mvtools = "C:\dev\wt_splatvk\build_vk\bin"      # needs the public GPU interface 0.2 (see README, Vulkan)
global ffms2 = "C:\dev\mvtools\release\mvtools_gpu_qtgmc_2026-12-24\plugins\ffms2.dll"

LoadPlugin(ScriptDir() + "..\build\bin\avslavfi.dll")
LoadPlugin(mvtools + "\mvtools2.dll")
LoadPlugin(mvtools + "\cudafilters.dll")
LoadPlugin(ffms2)

function TestClip() {
    return my_file != "" ? FFmpegSource2(my_file, atrack=-1).ConvertToYUV420() :
    \   LavfiSource("testsrc2=s=1280x720:r=25,format=yuv420p[v];sine=f=440:r=48000,aformat=channel_layouts=stereo[a]", frames=1500)
}
