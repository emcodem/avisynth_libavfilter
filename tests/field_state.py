# field state of clip and frames after field filters (see TODO.md); run it in tests/out
import subprocess
P=r'LoadPlugin("C:\dev\avisynth_libavfilter\build\bin\avslavfi.dll")'
B='LavfiSource("testsrc2=s=320x240:r=25,format=yuv420p", frames=20)'
C=[("source",B),("avs TFF",B+'.AssumeTFF()'),("avs BFF",B+'.AssumeBFF()'),
("avs SeparateFields (reference)",B+'.AssumeTFF().SeparateFields()'),
("TFF > null",B+'.AssumeTFF().Lavfi("null")'),("BFF > null",B+'.AssumeBFF().Lavfi("null")'),
("TFF > separatefields",B+'.AssumeTFF().Lavfi("separatefields")'),("BFF > separatefields",B+'.AssumeBFF().Lavfi("separatefields")'),
("TFF > separatefields > avs Weave",B+'.AssumeTFF().Lavfi("separatefields").Weave()'),
("avs SeparateFields > null",B+'.AssumeTFF().SeparateFields().Lavfi("null")'),
("avs SeparateFields > weave",B+'.AssumeTFF().SeparateFields().Lavfi("weave")'),
("TFF > yadif=1",B+'.AssumeTFF().Lavfi("yadif=1")'),("TFF > setfield=bff",B+'.AssumeTFF().Lavfi("setfield=bff")'),
("prog > tinterlace",B+'.Lavfi("tinterlace=interleave_top")'),("TFF > setfield=prog",B+'.AssumeTFF().Lavfi("setfield=prog")'),
("source setfield=tff",'LavfiSource("testsrc2=s=320x240:r=25,format=yuv420p,setfield=tff", frames=20)')]
for i,(n,s) in enumerate(C):
    open(f'fld{i}.txt','w').close()
    open(f'fld{i}.avs','w').write(f'''{P}
{s}
global k = last
WriteFile("fld{i}.txt", """String(k.Width)+"x"+String(k.Height)+" fieldbased="+String(k.IsFieldBased())+" parity="+String(k.GetParity(current_frame))+" prop="+String(propGetInt("_FieldBased"))""")''')
    e=subprocess.run(["ffmpeg","-nostdin","-v","error","-i",f"fld{i}.avs","-frames:v","3","-f","null","-"],capture_output=True,text=True).stderr
    L=open(f'fld{i}.txt').read().split('\n')[:2]; print(f"{n:34}",' | '.join(L),e[:200])
