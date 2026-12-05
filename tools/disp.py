import cv2, numpy as np, sys
from scipy.ndimage import median_filter
for fn in sys.argv[1:]:
    cap=cv2.VideoCapture(fn); v=[]; win=None; prev=None
    while True:
        ok,f=cap.read()
        if not ok: break
        g=cv2.cvtColor(f,cv2.COLOR_BGR2GRAY); h,w=g.shape; w2=w//2
        L=cv2.resize(g[:, :w2],(640,400),interpolation=cv2.INTER_AREA).astype(np.float32); R=cv2.resize(g[:, w2:],(640,400),interpolation=cv2.INTER_AREA).astype(np.float32)
        sig=float(L.mean())+float(R.mean())
        if prev is not None and abs(sig-prev)<1e-5: continue
        prev=sig
        if win is None: win=cv2.createHanningWindow((640,400),cv2.CV_32F)
        (dx,dy),r=cv2.phaseCorrelate(L,R,win); v.append((dx,dy,r))
    a=np.array(v); d=a[:,0]-median_filter(a[:,0],31); k=np.where(np.abs(d)>0.25)[0]
    ev=[j for i,j in enumerate(k) if i==0 or j-k[i-1]>2]
    print('%s: %d new frames, median disparity %.2f, outlier frames %d in %d events; at %s'%('/'.join(fn.split('/')[-2:]),len(a),np.median(a[:,0]),len(k),len(ev),' '.join('%d(%.1f)'%(j,d[j]) for j in ev[:25])))
