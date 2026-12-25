# Sound filters; below the picture the sound as a waveform. Needs a clip with sound.
Import(ScriptDir() + "load.avsi")

c = TestClip()
c = c.Lavfi("tremolo=f=2:d=0.8,volume=0.5")
wave = c.Lavfi("showwaves=s=" + String(c.Width) + "x200:mode=cline:r=" + String(c.FrameRateNumerator) + "/" + String(c.FrameRateDenominator) + ",format=yuv420p")
StackVertical(c, wave)
