# One graph, two outputs: an array of clips.
Import(ScriptDir() + "load.avsi")

c = TestClip()
r = c.Lavfi("split[a][b];[a]hflip[c];[b]edgedetect,format=yuv420p[d]")
StackHorizontal(r[0], r[1])
