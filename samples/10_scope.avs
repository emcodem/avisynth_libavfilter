# Video and audio analysis on one screen (LavfiScope.avsi), after FranceBB's VideoTek.
Import(ScriptDir() + "load.avsi")
Import(ScriptDir() + "LavfiScope.avsi")

file  = "C:\dev\mvtools\TESTFILES\SPORT_F1_TEST_UHD_HDR_HLG_50p_16x9_2tracks_1ch.mxf"
index = ScriptDir() + "10_scope.ffindex"     # delete it after changing the file
FFIndex(file, cachefile=index, indexmask=-1) # all sound tracks; takes a moment the first time

v = FFVideoSource(file, cachefile=index)
Prefetch(1)
a = MergeChannels(FFAudioSource(file, track=1, cachefile=index), FFAudioSource(file, track=2, cachefile=index))
AudioDub(v, a)                               # one sound track only: AudioDub(v, FFAudioSource(file, cachefile=index))

LavfiScope(type="nits")                      # HLG is detected; or: type="volts", mode="PQ", zoom=4, matrix="709", gpu=false
