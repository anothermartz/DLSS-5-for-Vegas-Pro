import sys,os; sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
from test import *
ofx,path=sys.argv[1:3]; here=os.path.dirname(os.path.abspath(__file__)); fr=clip(path,60); inp=here+"\\in.raw"
with open(inp,"wb") as h: [h.write(s.raw) for s in fr]
def go(name,n,*a,b=1,i=inp):
    o=here+"\\out.raw"; r=subprocess.run([here+"\\host\\host.exe",ofx,i,o,str(W),str(H),str(b),str(n),*a],capture_output=True,text=True); print(name,"| exit",r.returncode,"|",r.stdout.strip().replace("\n"," | "),flush=True)
    d=open(o,"rb").read(); return [C.create_string_buffer(d[k*size*b:(k+1)*size*b],size*b) for k in range(n)]
a=go("defaults",60); dll=load(ofx); e=[render(dll,s,i,1,hlMix=1)[1] for i,s in enumerate(fr[:12])]
print("plugin vs engine, frame 11:",diff(a[11],e[11])); print("vs source:",diff(a[59],fr[59]))
b=go("strength 0",3,"strength=0"); print("  equals source:",all(x.raw==y.raw for x,y in zip(b,fr)))
b=go("source view",3,"view=1"); print("  equals source:",all(x.raw==y.raw for x,y in zip(b,fr)))
go("motion map",6,"view=2"); go("highlight view",3,"view=3"); go("everything set",6,"style=2","automask=1","skin=1","motion=3","hlprotect=0","linear=0","intensity=0.7")
with open(here+"\\in16.raw","wb") as h: [h.write(bytes(x for v in s.raw for x in (v,v))) for s in fr[:2]]
b=go("16-bit",2,b=2,i=here+"\\in16.raw"); print("  vs 8-bit:",diff(C.create_string_buffer(b[0].raw[1::2],size),a[0]))
w=subprocess.Popen(["ffmpeg","-y","-v","error","-f","rawvideo","-pix_fmt","rgba","-s","1920x1080","-r","60","-i","-","-c:v","libx264","-preset","ultrafast","-crf","12","-pix_fmt","yuv420p",here+"\\new.mp4"],stdin=subprocess.PIPE); [w.stdin.write(x.raw) for x in a]; w.stdin.close(); w.wait()
for s,n in((fr[59],"a_source"),(a[59],"b_new")): subprocess.run(["ffmpeg","-y","-v","error","-f","rawvideo","-pix_fmt","rgba","-s","1920x1080","-i","-",here+f"\\{n}.png"],input=s.raw)
sys.stdout.flush(); os._exit(0)
