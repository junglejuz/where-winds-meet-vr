import sys, numpy as np
from PIL import Image
d='/mnt/user-data/uploads/WhereWindsMeet/agent/captures/%s/'%sys.argv[1]
def load(n): return np.asarray(Image.open(d+n).convert('L'),dtype=np.float32)
def sharp(a): return (np.abs(np.diff(a,axis=1)).mean()+np.abs(np.diff(a,axis=0)).mean())/2
def disp(L,R,y0,y1,x0,x1,rng=60):
    a=L[y0:y1,x0:x1]; best=(1e9,0)
    for s in range(-rng,rng+1):
        b=R[y0:y1,x0+s:x1+s]
        if b.shape!=a.shape: continue
        e=np.abs(a-b).mean()
        if e<best[0]: best=(e,s)
    return best[1], round(best[0],1)
for t in sys.argv[2:]:
    L=load(t+'_eye_left.bmp'); R=load(t+'_eye_right.bmp'); H,W=L.shape
    print(t, L.shape, 'sharp L %.2f R %.2f ratio %.3f'%(sharp(L),sharp(R),sharp(R)/sharp(L)), 'mean', round(L.mean(),1), round(R.mean(),1),
          'disp ground', disp(L,R,int(H*.8),int(H*.95),int(W*.3),int(W*.6)), 'player', disp(L,R,int(H*.5),int(H*.75),int(W*.42),int(W*.58)), 'far', disp(L,R,int(H*.1),int(H*.3),int(W*.3),int(W*.6)))
