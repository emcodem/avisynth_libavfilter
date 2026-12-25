# mvtools denoising and FFmpeg Vulkan filters in one chain; the frames stay on the GPU until CudaDownload.
Import(ScriptDir() + "load.avsi")

c = TestClip().LavfiVk("avgblur_vulkan=sizeX=3")          # FFmpeg -> token frames
sup = c.CudaMSuper(pel=2)
bv = sup.CudaMAnalyse(isb=true,  blksize=16, overlap=8, search=3, searchparam=2)
fv = sup.CudaMAnalyse(isb=false, blksize=16, overlap=8, search=3, searchparam=2)
CudaMDegrain1(c, sup, bv, fv, thSAD=400)                  # mvtools
LavfiVk("scale_vulkan=w=960:h=540")                       # FFmpeg again
CudaDownload()
# Prefetch(6)                                             # try it with and without
