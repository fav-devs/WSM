import socket,struct,time,sys,threading
P=int(sys.argv[1])
def conn():
    s=socket.create_connection(("10.0.2.2",P)); s.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1); return s
def rd(s,n):
    b=bytearray()
    while len(b)<n:
        d=s.recv(n-len(b)); 
        if not d: raise EOFError
        b+=d
    return bytes(b)
paths=["d%02d/f%d"%(i%50,i) for i in range(2000)]
s=conn(); t=time.time()
for p in paths:
    s.sendall(b"GET %s\n"%p.encode()); n=struct.unpack('<I',rd(s,4))[0]; rd(s,n)
d=time.time()-t; print("sequential GET 4KiB: %.0f files/s (%.2f ms each)"%(2000/d,d/2000*1000))
t=time.time()
for p in paths:
    s.sendall(b"STAT %s\n"%p.encode()); rd(s,16)
d=time.time()-t; print("sequential STAT: %.0f/s"%(2000/d))
W=32; t=time.time(); i=0; out=0
def feeder():
    for p in paths: s.sendall(b"GET %s\n"%p.encode())
th=threading.Thread(target=feeder); th.start()
for _ in paths:
    n=struct.unpack('<I',rd(s,4))[0]; rd(s,n)
th.join(); d=time.time()-t; print("pipelined GET 4KiB: %.0f files/s"%(2000/d))
# bulk: 4 connections, 1MiB reads, 256MB file
def bulk(k,res):
    c=conn(); tot=0
    for off in range(k,256,4):
        c.sendall(b"RD big.bin %d %d\n"%(off<<20,1<<20)); n=struct.unpack('<I',rd(c,4))[0]; rd(c,n); tot+=n
    res.append(tot)
for nconn in (1,4):
    res=[]; t=time.time(); ths=[threading.Thread(target=bulk,args=(k,res)) for k in range(nconn)] if nconn>1 else None
    if nconn==1:
        c=conn(); tot=0
        for off in range(128):
            c.sendall(b"RD big.bin %d %d\n"%(off<<20,1<<20)); n=struct.unpack('<I',rd(c,4))[0]; rd(c,n); tot+=n
        print("bulk read 1 conn: %.0f MB/s"%(tot/1048576/(time.time()-t)))
    else:
        for x in ths: x.start()
        for x in ths: x.join()
        print("bulk read 4 conn: %.0f MB/s"%(sum(res)/1048576/(time.time()-t)))
