import ctypes as C, subprocess, sys, time, statistics, math, array, os
W,H=1920,1080; size=W*H*4
i32,f,p=C.c_int32,C.c_float,C.c_void_p
class Frame(C.Structure):
    _fields_=[("width",i32),("height",i32),("format",i32),("reset",i32),("session",C.c_uint64),("frame",C.c_double),("src",p),("srcPitch",C.c_int64),("dst",p),("dstPitch",C.c_int64)]+\
    [(n,i32) for n in "motion preset style autoMask uiCorrection linearLight view lessLag sameLook saveMemory".split()]+[(n,f) for n in "intensity localStructure localTone skin globalTone detail color hlStart hlEnd hlMix".split()]+[("depth",p)]
T="copyIn submit wait copyOut gpuPrep gpuMotion gpuNeural gpuFinish".split()
class Tm(C.Structure): _fields_=[(n,f) for n in T]+[("usedMotion",i32),("reset",i32)]
def load(ofx):
    d=C.CDLL(ofx); d.NrTestRender.argtypes=[C.POINTER(Frame),C.POINTER(Tm)]; return d
def clip(path,n,ss="5"):
    r=subprocess.run(["ffmpeg","-v","error","-ss",ss,"-i",path,"-frames:v",str(n),"-f","rawvideo","-pix_fmt","rgba","-"],stdout=subprocess.PIPE).stdout
    return [C.create_string_buffer(r[i*size:(i+1)*size],size) for i in range(n)]
def render(dll,src,frame,sess=1,**kw):
    out=C.create_string_buffer(size); q=Frame(width=W,height=H,session=sess,frame=frame,src=C.addressof(src),srcPitch=W*4,dst=C.addressof(out),dstPitch=W*4,
      motion=2,intensity=1,localStructure=1,localTone=1,skin=-1,globalTone=-1,detail=1,color=1,hlStart=.8,hlEnd=.95,hlMix=0)
    for k,v in kw.items(): setattr(q,k,v)
    t=Tm(); a=time.perf_counter(); ok=dll.NrTestRender(C.byref(q),C.byref(t)); ms=(time.perf_counter()-a)*1000
    return ok,out,ms,t
def diff(a,b,step=7):
    x,y=a.raw[::step],b.raw[::step]; d=[abs(i-j) for i,j in zip(x,y)]; m=sum(d)/len(d); s=sum(i*i for i in d)/len(d)
    return f"avg {m:.3f} max {max(d)} psnr {99 if not s else 10*math.log10(65025/s):.1f}"+(" IDENTICAL" if a.raw==b.raw else "")
def bench(dll,fr,name,sess,**kw):
    r=[render(dll,s,i,sess,**kw) for i,s in enumerate(fr)]
    if not all(x[0] for x in r): print(name,"FAILED at",[x[0] for x in r].index(0)); return r
    k=r[5:]; print(f"{name:22s} median {statistics.median(x[2] for x in k):6.1f} ms  max {max(x[2] for x in k):6.1f}  first {r[0][2]:.0f} | "+" ".join(f"{n} {statistics.median(getattr(x[3],n) for x in k):.1f}" for n in T)+f" | motion used {sum(x[3].usedMotion for x in r)}/{len(r)}",flush=True); return r
