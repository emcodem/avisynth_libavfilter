# bwdif on the GPU, double rate, from an interlaced clip.
Import(ScriptDir() + "load.avsi")

TestClip().AssumeTFF().SeparateFields().SelectEvery(4, 0, 3).Weave()     # makes it interlaced
propSet("_FieldBased", 2)
LavfiVk("bwdif_vulkan=1").CudaDownload()
