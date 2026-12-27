# order of the fields, compared with AviSynth's own filters (see TODO.md; weave without its option is wrong for BFF)
import run_tests as t
B='LavfiSource("testsrc2=s=320x240:r=25,format=yuv420p", frames=20)'
def g(s): 
    r=t.avs('fo',s); return r[1] or r[2][:200]
def cmp(a,b): 
    if a==b: return "same order as AviSynth"
    sw=[b[i^1] for i in range(len(b))]; return "FIELDS SWAPPED" if a==sw else f"different {len(a)}/{len(b)}"
for src,n in ((B,"source with _FieldBased=0"),(B+'.propDelete("_FieldBased")',"source without the property")):
    for p in ("TFF","BFF"):
        r=g(f'{src}.Assume{p}().SeparateFields()')
        print(f"{n}, Assume{p}: separatefields:",cmp(g(f'{src}.Assume{p}().Lavfi("separatefields")'),r))
    r=g(f'{src}.AssumeTFF()'); 
    for p in ("TFF","BFF"):
        s=f'{src}.Assume{p}().SeparateFields()'
        a=g(s+'.Lavfi("weave")'); print(f"   {n}, {p} fields > weave: ", "correct" if a==g(s+'.Weave()') else "WRONG pictures", len(a))
print("yadif, AssumeTFF, with property 0 vs. without:", g(B+'.AssumeTFF().Lavfi("yadif=1")')==g(B+'.propDelete("_FieldBased").AssumeTFF().Lavfi("yadif=1")'))
