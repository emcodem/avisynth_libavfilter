# Picture in picture, the small one moves.
Import(ScriptDir() + "load.avsi")

c = TestClip()
small = c.Lavfi("scale=320:-2,hue=s=0")
Lavfi(c, small, "[0:v][1:v]overlay=x='40+200*abs(sin(t))':y=40")
