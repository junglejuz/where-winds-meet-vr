import numpy as np, sys, collections
from cdump import load
np.set_printoptions(precision=3,suppress=True,linewidth=200)
def count(fn):
    x=load(fn); vp=x['vp']; n0=vp[3,:3]/np.linalg.norm(vp[3,:3]); cam=x['cam']
    c=collections.Counter(); ex={}
    for a,r in x['regs']:
        if len(r)<4: continue
        with np.errstate(all='ignore'):
            L=np.linalg.norm(r[:,:3].astype(np.float64),axis=1)
            g0,g1,g2,g3=r[:-3],r[1:-2],r[2:-1],r[3:]
            l0,l1,l2,l3=L[:-3],L[1:-2],L[2:-1],L[3:]
            ok=(abs(l3-1)<2e-3)&(l2<1e-2)&(g2[:,3]>1e-4)&(g2[:,3]<=1.0)&(l0>0.2)&(l0<200)&(l1>0.2)&(l1<200)
            ok&=(abs((g0[:,:3]*g3[:,:3]).sum(1))<0.02*l0)&(abs((g1[:,:3]*g3[:,:3]).sum(1))<0.02*l1)
        for i in np.where(ok)[0]:
            M=np.array([g0[i,:3],g1[i,:3],g3[i,:3]],dtype=np.float64); t=np.array([g0[i,3],g1[i,3],g3[i,3]],dtype=np.float64)
            try: p=-np.linalg.solve(M,t)
            except Exception: continue
            dn=float(np.linalg.norm(g3[i,:3]-n0)); dp=float(np.linalg.norm(p-cam))
            k=('sameDir' if dn<0.02 else 'otherDir', 'atCam' if dp<0.5 else ('origin' if np.linalg.norm(p)<1e-3 else 'elsewhere'), tuple(np.round(g3[i],2)) if dn>=0.02 else 0)
            c[k]+=1; ex[k]=(p,l0[i],l1[i])
    print(fn.split('captures/')[-1],'cam',cam)
    for k,v in c.most_common(9): print('   ',v,k,ex[k][0],round(ex[k][1],2),round(ex[k][2],2))
for fn in sys.argv[1:]: count(fn)
