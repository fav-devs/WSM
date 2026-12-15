import socket,sys,time
H="10.0.2.2"; P=int(sys.argv[1]); N=int(sys.argv[2])
def conn(m):
    s=socket.create_connection((H,P)); s.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1); s.sendall(m); return s
s=conn(b'S'); b=b'x'*(1<<20); t=time.time()
for _ in range(N): s.sendall(b)
s.shutdown(socket.SHUT_WR); s.close(); print("guest->host MBps %.0f"%(N/(time.time()-t)))
s=conn(b'R'); s.sendall(b"%d\n"%N+b' '*(15-len(str(N)))); t=time.time(); r=0
while r<N<<20:
    d=s.recv(1<<20)
    if not d: break
    r+=len(d)
print("host->guest MBps %.0f"%(r/1048576/(time.time()-t)))
s=conn(b'E'); L=[]
for _ in range(2000):
    t=time.perf_counter(); s.sendall(b'p'); s.recv(1); L.append(time.perf_counter()-t)
L.sort(); print("rtt 1B median %.0f us p99 %.0f us"%(L[1000]*1e6,L[1980]*1e6))
