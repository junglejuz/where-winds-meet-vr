import numpy as np, csv, sys
m=np.load(sys.argv[1]); rows=list(csv.DictReader(open(sys.argv[2])))[:len(m)]
new=np.array([int(r['new_frame']) for r in rows])
def yawof(p):
    q=np.array([[float(r[p+'_q'+c]) for c in 'xyzw'] for r in rows])
    return np.degrees(np.arctan2(2*(q[:,3]*q[:,1]+q[:,0]*q[:,2]),1-2*(q[:,1]**2+q[:,0]**2)))
idx=np.where(new==1)[0]
for p in (sys.argv[3:] or ['rend','head']):
    y=yawof(p)[idx]; dy=np.diff(y); L=m[idx,3][1:]; R=m[idx,6][1:]
    for lag in (-2,-1,0,1,2):
        a=dy[2:-2]; b=np.roll(L,-lag)[2:-2]; c=np.roll(R,-lag)[2:-2]
        print(p,'image motion vs yaw step, image later by %+d frames: corr L %.3f R %.3f'%(lag,np.corrcoef(a,b)[0,1],np.corrcoef(a,c)[0,1]))
print('L vs R motion corr same frame %.4f, R one later %.4f, R one earlier %.4f'%(np.corrcoef(m[idx,3][2:-2],m[idx,6][2:-2])[0,1],np.corrcoef(m[idx,3][2:-3],m[idx,6][3:-2])[0,1],np.corrcoef(m[idx,3][3:-2],m[idx,6][2:-3])[0,1]))
