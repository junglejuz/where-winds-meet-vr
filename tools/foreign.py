import numpy as np, sys
from cdump import load
def count(fn):
    x=load(fn); vp=x['vp']; n0=vp[3,:3]/np.linalg.norm(vp[3,:3]); cam=x['cam']
    cur=foreign=0; fn_=[]
    for a,r in x['regs']:
        if len(r)<4: continue
        with np.errstate(all='ignore'):
            L=np.linalg.norm(r[:,:3].astype(np.float64),axis=1)
        g0,g1,g2,g3=r[:-3],r[1:-2],r[2:-1],r[3:]
        l0,l1,l2,l3=L[:-3],L[1:-2],L[2:-1],L[3:]
        with np.errstate(all='ignore'):
            ok=(abs(l3-1)<2e-3)&(l2<1e-2)&(g2[:,3]>1e-4)&(g2[:,3]<=1.0)&(l0>0.2)&(l0<200)&(l1>0.2)&(l1<200)
            ok&=(abs((g0[:,:3]*g3[:,:3]).sum(1))<0.02*l0)&(abs((g1[:,:3]*g3[:,:3]).sum(1))<0.02*l1)
            same=ok&(((g3[:,:3]-n0)**2).sum(1)<4e-4)
        cur+=int(same.sum()); f=ok&~same; foreign+=int(f.sum())
    return cur,foreign
for fn in sys.argv[1:]:
    print(fn.split('uploads/')[-1],count(fn))
