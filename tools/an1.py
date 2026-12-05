import numpy as np, csv
m=np.load('m.npy'); rows=list(csv.DictReader(open('/mnt/user-data/uploads/554559df-rec_20261201_043258.csv')))
new=np.array([int(r['new_frame']) for r in rows]); gf=np.array([int(r['game_frame']) for r in rows])
q=np.array([[float(r['rend_q'+c]) for c in 'xyzw'] for r in rows])
yaw=np.degrees(np.arctan2(2*(q[:,3]*q[:,1]+q[:,0]*q[:,2]),1-2*(q[:,1]**2+q[:,0]**2)))
pit=np.degrees(np.arcsin(np.clip(2*(q[:,3]*q[:,0]-q[:,1]*q[:,2]),-1,1)))
print('new frames',new.sum(),'of',len(new))
# picture changed?
chg=(m[:,9]>0.05)|(m[:,10]>0.05)
print('video frames where picture changed L',(m[:,9]>0.05).sum(),'R',(m[:,10]>0.05).sum(),'| changed but not new',(chg&(new==0)).sum(),'| new but unchanged',((~chg)&(new==1)).sum())
print('L changed, R not:',((m[:,9]>0.05)&(m[:,10]<=0.05)).sum(),' R changed, L not:',((m[:,10]>0.05)&(m[:,9]<=0.05)).sum())
idx=np.where(new==1)[0]
# per new frame: motions
np.set_printoptions(linewidth=250,precision=2,suppress=True)
print('i  gf  yaw  dyaw | Ldx Ldy | Rdx Rdy | LRdx LRdy | coldiff')
py=None
for k,i in enumerate(idx[200:330]):
    dy=yaw[i]-(py if py is not None else yaw[i]); py=yaw[i]
    print('%4d %6d %7.2f %6.2f | %7.2f %6.2f | %7.2f %6.2f | %7.2f %6.2f %.2f | %5.1f'%(i,gf[i],yaw[i],dy,m[i,3],m[i,4],m[i,6],m[i,7],m[i,11],m[i,12],m[i,13],m[i,14]))
