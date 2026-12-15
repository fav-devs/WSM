import socket,sys,os,threading,struct
root=sys.argv[2]
srv=socket.socket(); srv.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1); srv.bind(("127.0.0.1",int(sys.argv[1]))); srv.listen(8)
def h(c):
    c.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1); f=c.makefile('rb')
    while True:
        l=f.readline()
        if not l: break
        p=l.decode().split()
        if p[0]=='GET':
            try: d=open(os.path.join(root,p[1]),'rb').read()
            except Exception: d=b''; 
            c.sendall(struct.pack('<I',len(d))+d)
        elif p[0]=='RD':   # RD path off len
            with open(os.path.join(root,p[1]),'rb') as g: g.seek(int(p[2])); d=g.read(int(p[3]))
            c.sendall(struct.pack('<I',len(d))+d)
        elif p[0]=='STAT':
            try: st=os.stat(os.path.join(root,p[1])); c.sendall(struct.pack('<QQ',st.st_size,int(st.st_mtime)))
            except Exception: c.sendall(struct.pack('<QQ',0,0))
    c.close()
while True:
    c,_=srv.accept(); threading.Thread(target=h,args=(c,),daemon=True).start()
