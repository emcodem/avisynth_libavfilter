# hqdn3d remembers the frames before. After a jump it starts anew: preroll feeds it some frames first.
Import(ScriptDir() + "load.avsi")

c = TestClip()
c.Lavfi("hqdn3d=8", preroll=10)      # compare with: c.Lavfi("hqdn3d=8"), and preroll=-1 (from frame 0: exact, slow)
