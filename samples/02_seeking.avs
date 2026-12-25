# hqdn3d depends on all frames before: exact jumps run from frame 0, preroll makes scrubbing fast.
Import(ScriptDir() + "load.avsi")

c = TestClip()
c.Lavfi("hqdn3d=8", preroll=10)      # compare with: c.Lavfi("hqdn3d=8")
