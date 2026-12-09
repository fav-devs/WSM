import subprocess,time
def run(cmd,inp=None):
    t=time.time(); subprocess.run(cmd,input=inp,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL); return time.time()-t
for c in ["aes128-gcm@openssh.com","chacha20-poly1305@openssh.com","aes256-ctr"]:
    r=[]
    for _ in range(2):
        d=run(["ssh","-c",c,"-o","Compression=no","wsm","dd if=/dev/zero bs=1m count=200 2>/dev/null"]); u=run(["ssh","-c",c,"-o","Compression=no","wsm","cat >/dev/null"],b"\0"*200_000_000)
        r.append((200/d,200/u))
    print(c,"guest->host MB/s %.0f/%.0f  host->guest %.0f/%.0f"%(r[0][0],r[1][0],r[0][1],r[1][1]))
t=[run(["ssh","wsm","true"]) for _ in range(10)]; print("new ssh exec median ms %.0f"%(sorted(t)[5]*1000))
