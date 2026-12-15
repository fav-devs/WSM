#!/usr/bin/env python3
# Small-file + sequential benchmark. usage: gbench.py DIR [seqMB] [nfiles]
import os,sys,time,shutil,subprocess,hashlib
d=sys.argv[1]; seq=int(sys.argv[2]) if len(sys.argv)>2 else 256; n=int(sys.argv[3]) if len(sys.argv)>3 else 2000
root=os.path.join(d,"wsmbench"); shutil.rmtree(root,ignore_errors=True); os.makedirs(root)
res={}
def t(): return time.perf_counter()
# sequential write (1MiB blocks, fsync) and read (after purge not possible w/o sudo -> use F_NOCACHE)
import fcntl
buf=os.urandom(1<<20)
p=os.path.join(root,"seq.bin")
fd=os.open(p,os.O_WRONLY|os.O_CREAT|os.O_TRUNC); fcntl.fcntl(fd,48,1) # F_NOCACHE
a=t()
for i in range(seq): os.write(fd,buf)
os.fsync(fd); os.close(fd); b=t(); res["seq_write_MBps"]=seq/(b-a)
fd=os.open(p,os.O_RDONLY); fcntl.fcntl(fd,48,1)
a=t()
while os.read(fd,1<<20): pass
os.close(fd); b=t(); res["seq_read_MBps"]=seq/(b-a)
# small files: create n files of 4 KiB in 50 dirs
data=os.urandom(4096)
a=t()
for i in range(n):
    dd=os.path.join(root,"d%02d"%(i%50)); os.makedirs(dd,exist_ok=True)
    with open(os.path.join(dd,"f%d"%i),"wb") as f: f.write(data)
b=t(); res["create_files_per_s"]=n/(b-a)
a=t()
for i in range(n): os.stat(os.path.join(root,"d%02d"%(i%50),"f%d"%i))
b=t(); res["stat_per_s"]=n/(b-a)
a=t(); c=0
for r,ds,fs in os.walk(root): c+=len(fs)
b=t(); res["walk_files_per_s"]=c/(b-a)
a=t()
for i in range(n):
    with open(os.path.join(root,"d%02d"%(i%50),"f%d"%i),"rb") as f: f.read()
b=t(); res["read_small_per_s"]=n/(b-a)
a=t()
shutil.rmtree(root); b=t(); res["delete_per_s"]=n/(b-a)
print(" ".join("%s=%.1f"%(k,v) for k,v in res.items()))
