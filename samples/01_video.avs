# CPU video filters. All of these jump fast: scrub around.
Import(ScriptDir() + "load.avsi")

c = TestClip()
a = c.Lavfi("gblur=sigma=6").Subtitle("gblur")
b = c.Lavfi("eq=contrast=1.3:saturation=1.6").Subtitle("eq")
d = c.Lavfi("unsharp=7:7:1.5").Subtitle("unsharp")
StackVertical(StackHorizontal(c.Subtitle("source"), a), StackHorizontal(b, d))
