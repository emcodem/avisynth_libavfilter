# Prefetch: is the output the same, and what does it gain? Only meaningful on an idle machine. See TODO.md.
import time
import run_tests as t
S='LavfiSource("testsrc2=s=1920x1080:r=25,format=yuv420p", frames=8).Loop(30).Trim(0,199)\n'
C={"one light filter (gblur)":'Lavfi("gblur=sigma=8")',
"one single-threaded filter (signalstats)":'Lavfi("signalstats",preroll=1)',
"one temporal filter (hqdn3d)":'Lavfi("hqdn3d")',
"chain of 4 Lavfi (signalstats x4)":'\n'.join(['Lavfi("signalstats",preroll=1)']*4),
"Lavfi between AviSynth filters":'Blur(1.5).Blur(1.5).Sharpen(1)\nLavfi("signalstats",preroll=1)\nBlur(1.5).Blur(1.5).Sharpen(1)'}
for n,s in C.items():
    out=[]; ref=None
    for p in (0,4,8,24):
        best=1e9
        for k in range(2):
            a=time.time(); r=t.avs('pf',S+s+(f'\nPrefetch({p})' if p else '')); best=min(best,time.time()-a)
            ref=ref or r[1]; ok=r[1]==ref and len(ref)==200
            if not ok: print(n,p,"DIFFERENT",len(r[1]),r[2][:200])
        out.append(f"{p or 'none'}: {best:.1f}s")
    print(f"{n:42}",'  '.join(out),flush=True)
