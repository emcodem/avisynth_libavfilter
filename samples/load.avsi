# Loaded by all samples: plugins and the test clip.
global my_file = ""      # your own video, e.g. "D:\clips\test.mp4"; empty: a moving test picture with a tone
global scope_file = ""   # a video with sound for 10_scope.avs; empty: the test picture
# only needed by some samples
global mvtools = ""      # folder of the mvtools plugins, with the public GPU interface 0.3 (see README, Vulkan)
global ffms2 = ""        # ffms2.dll with its path, to read your own videos
# Your own values can also stand in a file local.avsi next to this one, as the same "global" lines. Git ignores it.
Exist(ScriptDir() + "local.avsi") ? Import(ScriptDir() + "local.avsi") : NOP()

# (next to the samples folder in a release, in build\bin after a build)
LoadPlugin(ScriptDir() + (Exist(ScriptDir() + "..\avslavfi.dll") ? "..\avslavfi.dll" : "..\build\bin\avslavfi.dll"))
Exist(mvtools + "\mvtools2.dll") ? LoadPlugin(mvtools + "\mvtools2.dll") : NOP()
Exist(mvtools + "\cudafilters.dll") ? LoadPlugin(mvtools + "\cudafilters.dll") : NOP()
Exist(ffms2) ? LoadPlugin(ffms2) : NOP()

function TestClip() {
    return my_file != "" ? FFmpegSource2(my_file, atrack=-1).ConvertToYUV420() :
    \   LavfiSource("testsrc2=s=1280x720:r=25,format=yuv420p[v];sine=f=440:r=48000,aformat=channel_layouts=stereo[a]", frames=1500)
}
