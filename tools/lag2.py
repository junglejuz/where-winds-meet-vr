import numpy as np, csv, sys
m=np.load(sys.argv[1]); rows=[r for r in csv.DictReader(open(sys.argv[2])) if r['encoded']=='1'][:len(m)]
p=sys.argv[3]
q=np.array([[float(r[p+'_q'+c]) for c in 'xyzw'] for r in rows]); yaw=np.degrees(2*np.arctan2(q[:,1],q[:,3]))
gf=np.array([int(r['game_frame']) for r in rows]); pos=np.cumsum(m[:len(rows),3])
first=[i for i in range(len(gf)) if i==0 or gf[i]!=gf[i-1]]
gaps=np.diff(gf[first]); 
y=yaw[first]; x=pos[first]; dy=np.diff(y); dx=np.diff(x)
ok=np.ones(len(dy),bool)
for lag in (-2,-1,0,1,2):
    a=dy[3:-3]; b=np.roll(dx,-lag)[3:-3]; print('image later than its pose label by %+d game frames: corr %.4f'%(lag,np.corrcoef(a,b)[0,1]))
print('game frames',len(first),'skipped numbers',int((gaps!=1).sum()))
