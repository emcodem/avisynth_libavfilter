# Vulkan filters without the token frames of mvtools: normal frames in and out.
Import(ScriptDir() + "load.avsi")

c = TestClip()
v = c.LavfiVk("avgblur_vulkan=sizeX=15,hflip_vulkan,hwdownload,format=yuv420p")
StackHorizontal(c, v)
