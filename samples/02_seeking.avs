# A loudness meter (EBU R128) and jumps. Click far away on the slider, e.g. to frame 1000, then look at the numbers:
#   M  momentary, the last 0.4 s     S  short-term, the last 3 s     I  integrated, everything since the start
# preroll=0: the meter starts at the jump. S needs 3 s and I has forgotten what was before.
# preroll=75: it got the 3 s before (75 frames), so M and S are right. I cannot be: it needs the whole clip.
# preroll=-1: from frame 0, everything is right, but slow far into a long clip.
# Small steps back show the old values: those frames are still in the cache. More: docs\SEEKING.md
Import(ScriptDir() + "load.avsi")

# (sound that changes: loud for the first 20 s, then quiet, with a slow swell)
c = LavfiSource("color=black:s=64x64:r=25,format=yuv420p[v];" +
\   "aevalsrc='(if(lt(t,20),0.5,0.05)*(1.2+sin(t)))*sin(2*PI*1000*t)':s=48000,aformat=channel_layouts=stereo[a]", frames=1500)

function Meter(clip c, int preroll) {
    return c.Lavfi("[0:a]ebur128=video=1:size=640x480[v][a];[a]anullsink;[v]fps=25,format=yuv444p", preroll=preroll, frames=c.FrameCount)
    \   .AddBorders(0, 30, 0, 0).Subtitle("preroll=" + String(preroll), size=24)
}
StackHorizontal(c.Meter(0), c.Meter(75), c.Meter(-1))
