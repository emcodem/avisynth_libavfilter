# All filters of FFmpeg that make a picture, in one UHD frame: 8 x 6 tiles of 480 x 360, 25 fps.
LoadPlugin(ScriptDir() + (Exist(ScriptDir() + "..\avslavfi.dll") ? "..\avslavfi.dll" : "..\build\bin\avslavfi.dll"))

movie_file = ""          # a video for the filter "movie", e.g. "D:\clips\test.mp4"; empty: that tile stays black
global seconds = 60

global frames = seconds * 25
global fit = ",fps=25,scale=480:332:force_original_aspect_ratio=decrease,setsar=1,format=yuv420p,pad=480:332:-1:-1"

function Label(clip c, string name) {
    return c.KillAudio().AssumeFPS(25).AddBorders(0, 28, 0, 0, color=$202020).Subtitle(name, align=8, y=3, size=22)
}
# no input, moving
function Src(string name, string graph) { return LavfiSource(graph + fit, frames=frames, threads=1).Label(name) }
# no input, always the same picture: made once
function Still(string name, string graph) { return LavfiSource(graph + fit, frames=1, threads=1).Label(name).Loop(frames) }
# sound in, picture out
function Snd(clip c, string name, string graph) { return c.Lavfi(graph + fit, frames=frames, threads=1).Label(name) }
# sound in, one picture of the whole sound
function Pic(clip c, string name, string graph) { return c.Lavfi(graph + fit, frames=1, threads=1).Label(name).Loop(frames) }

# the sound: two gliding tones that get louder and softer, different left and right
snd = LavfiSource("color=s=64x64:r=25,format=yuv420p[v];" +
\   "aevalsrc='0.5*sin(2*PI*300*t+200*sin(t))*(0.6+0.4*sin(3*t))|0.4*sin(2*PI*900*t+500*sin(0.7*t))*(0.6+0.4*cos(2*t))':s=48000:c=stereo[a]",
\   frames=frames)

none = BlankClip(length=frames, width=480, height=360, pixel_type="YV12", fps=25).KillAudio()
movie_path = movie_file.ReplaceStr("\", "/").ReplaceStr(":", "\:")
mov = movie_file == "" ? none.Subtitle("movie: set movie_file", align=5, size=22) : Src("movie", "movie='" + movie_path + "'")

StackVertical(
\ StackHorizontal(
\   Src("testsrc", "testsrc=s=480x332:r=25"),
\   Src("testsrc2", "testsrc2=s=480x332:r=25"),
\   Src("mptestsrc", "mptestsrc=r=25:t=ring1"),
\   Still("smptebars", "smptebars=s=480x332:r=25"),
\   Still("smptehdbars", "smptehdbars=s=480x332:r=25"),
\   Still("pal75bars", "pal75bars=s=480x332:r=25"),
\   Still("pal100bars", "pal100bars=s=480x332:r=25"),
\   Still("rgbtestsrc", "rgbtestsrc=s=480x332:r=25")),
\ StackHorizontal(
\   Still("yuvtestsrc", "yuvtestsrc=s=480x332:r=25"),
\   Still("colorchart", "colorchart=r=25"),
\   Still("colorspectrum", "colorspectrum=s=480x332:r=25"),
\   Still("allrgb", "allrgb=r=25"),
\   Still("allyuv", "allyuv=r=25"),
\   Still("haldclutsrc", "haldclutsrc=6:r=25"),
\   Still("color", "color=c=orange:s=480x332:r=25"),
\   Still("color_vulkan", "color_vulkan=c=teal:s=480x332:r=25:format=yuv420p,hwdownload,format=yuv420p")),
\ StackHorizontal(
\   Still("nullsrc (undefined contents)", "nullsrc=s=480x332:r=25"),
\   Src("zoneplate", "zoneplate=s=480x332:r=25:kx2=300:ky2=300:kt=5,format=gray"),
\   Src("cellauto", "cellauto=s=480x332:r=25:rule=110"),
\   Src("gradients", "gradients=s=480x332:r=25:speed=0.05:seed=1"),
\   Src("life", "life=s=240x166:r=25:mold=10:life_color=lime:death_color=blue:mold_color=navy:seed=1"),
\   Src("mandelbrot", "mandelbrot=s=480x332:r=25"),
\   Src("perlin", "perlin=s=480x332:r=25:octaves=4:tscale=2"),
\   Src("sierpinski", "sierpinski=s=480x332:r=25:seed=1")),
\ StackHorizontal(
\   Src("avsynctest", "avsynctest=s=480x332:fr=25[a][v];[a]anullsink;[v]null"),
\   mov,
\   snd.Snd("showwaves", "showwaves=s=480x332:r=25:mode=cline:split_channels=1"),
\   snd.Pic("showwavespic", "showwavespic=s=480x332:split_channels=1"),
\   snd.Snd("showspectrum", "showspectrum=s=480x332:slide=scroll:fscale=log"),
\   snd.Pic("showspectrumpic", "showspectrumpic=s=480x332:legend=0:fscale=log"),
\   snd.Snd("showcqt", "showcqt=s=960x664:r=25"),
\   snd.Snd("showcwt", "showcwt=s=480x332:r=25:max=2000")),
\ StackHorizontal(
\   snd.Snd("showfreqs", "showfreqs=s=480x332:r=25"),
\   snd.Snd("avectorscope", "avectorscope=s=332x332:r=25:zoom=1.5:draw=line"),
\   snd.Snd("a3dscope", "a3dscope=s=480x332:r=25"),
\   snd.Snd("showspatial", "showspatial=s=332x332:r=25"),
\   snd.Snd("aphasemeter", "aphasemeter=s=480x332:r=25:video=1[a][v];[a]anullsink;[v]null"),
\   snd.Snd("showvolume", "showvolume=w=480:h=60:r=25"),
\   snd.Snd("ahistogram", "ahistogram=s=480x332:r=25"),
\   snd.Snd("abitscope", "abitscope=s=480x332:r=25")),
\ StackHorizontal(
\   snd.Snd("ebur128", "ebur128=video=1:framelog=quiet[v][a];[a]anullsink;[v]null"),
\   snd.Snd("adrawgraph", "astats=metadata=1:reset=1,adrawgraph=m1=lavfi.astats.Overall.RMS_level:min=-60:max=0:s=480x332:r=25"),
\   snd.Snd("agraphmonitor", "agraphmonitor=s=480x332:r=25"),
\   none, none, none, none, none))
AudioDub(snd)
Prefetch(8)
