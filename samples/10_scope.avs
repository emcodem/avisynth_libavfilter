# Video and audio analysis on one screen (LavfiScope.avsi), after FranceBB's VideoTek.
Import(ScriptDir() + "load.avsi")
Import(ScriptDir() + "LavfiScope.avsi")

file  = scope_file                               # your video: set it in load.avsi, or write it here
if (file != "") {
    index = ScriptDir() + "10_scope.ffindex"     # delete it after changing the file
    FFIndex(file, cachefile=index, indexmask=-1) # all sound tracks; takes a moment the first time
    v = FFVideoSource(file, cachefile=index).Prefetch(1)
    a = MergeChannels(FFAudioSource(file, track=1, cachefile=index), FFAudioSource(file, track=2, cachefile=index))
    AudioDub(v, a)                               # one sound track only: AudioDub(v, FFAudioSource(file, cachefile=index))
} else {
    TestClip()
}

LavfiScope(type="nits")                      # HLG is detected; or: type="volts", mode="PQ", zoom=4, matrix="709", gpu=false
