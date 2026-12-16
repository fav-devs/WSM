import socket,sys,time,threading
# TCP sink/echo on 127.0.0.1:PORT. mode per-connection: first byte 'S' sink, 'R' source(send N MiB), 'E' echo
srv=socket.socket(); srv.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1); srv.bind(("127.0.0.1",int(sys.argv[1]))); srv.listen(4)
def h(c):
    m=c.recv(1); c.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
    if m==b'S':
        while c.recv(1<<20): pass
    elif m==b'R':
        n=int(c.recv(16).split(b'\n')[0]); b=b'x'*(1<<20)
        for _ in range(n): c.sendall(b)
    elif m==b'E':
        while True:
            d=c.recv(65536)
            if not d: break
            c.sendall(d)
    c.close()
while True:
    c,_=srv.accept(); threading.Thread(target=h,args=(c,),daemon=True).start()
