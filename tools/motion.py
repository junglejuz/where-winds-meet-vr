import cv2, numpy as np, sys
cap=cv2.VideoCapture(sys.argv[1]); out=[]; pL=pR=None; n=0
win=None
while True:
    ok,f=cap.read()
    if not ok: break
    g=cv2.cvtColor(f,cv2.COLOR_BGR2GRAY)
    L=cv2.resize(g[:, :1920],(960,800),interpolation=cv2.INTER_AREA).astype(np.float32)
    R=cv2.resize(g[:, 1920:],(960,800),interpolation=cv2.INTER_AREA).astype(np.float32)
    if win is None: win=cv2.createHanningWindow((960,800),cv2.CV_32F)
    row=[n, float(L.mean()), float(R.mean())]
    if pL is not None:
        (dx,dy),r=cv2.phaseCorrelate(pL,L,win); row+=[dx,dy,r]
        (dx,dy),r=cv2.phaseCorrelate(pR,R,win); row+=[dx,dy,r]
        row+=[float(np.abs(L-pL).mean()), float(np.abs(R-pR).mean())]
    else: row+=[0]*8
    (dx,dy),r=cv2.phaseCorrelate(L,R,win); row+=[dx,dy,r]
    # colour stats lower half for flash
    s=cv2.resize(f,(480,200)).astype(np.float32)
    row+=[float(np.abs(s[100:190,40:200].mean(axis=(0,1))-s[100:190,280:440].mean(axis=(0,1))).sum())]
    out.append(row); pL,pR=L,R; n+=1
np.save(sys.argv[2],np.array(out)); print(n)
