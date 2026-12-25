# What a filter measures comes out as frame properties.
Import(ScriptDir() + "load.avsi")

TestClip().Lavfi("signalstats")
propShow()
