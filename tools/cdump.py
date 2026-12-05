import numpy as np, struct
def load(fn):
    b=open(fn,'rb').read(); assert b[:4]==b'D12C'
    hd=np.frombuffer(b[4:132],dtype=np.float32); mb=struct.unpack_from('<Q',b,132)[0]; o=140; regs=[]
    while o<len(b):
        a,n=struct.unpack_from('<QI',b,o); o+=12; regs.append((a,np.frombuffer(b[o:o+n-(n%16)],dtype=np.float32).reshape(-1,4))); o+=n
    return dict(cam=hd[0:3],vp=hd[3:19].reshape(4,4),D=hd[19:22],W=hd[22],H=hd[23],block=mb,regs=regs)
