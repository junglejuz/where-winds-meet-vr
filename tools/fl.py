import numpy as np, csv
m=np.load('m.npy'); rows=list(csv.DictReader(open('/mnt/user-data/uploads/554559df-rec_20261201_043258.csv')))
new=np.array([int(r['new_frame']) for r in rows]); idx=np.where(new==1)[0]
lr=m[idx,11]; ly=m[idx,12]; rr=m[idx,13]; col=m[idx,14]
from scipy.ndimage import median_filter
def out(name,a,th):
    d=a-median_filter(a,21); k=np.where(np.abs(d)>th)[0]; print(name,'outliers',len(k)); 
    for j in k[:60]: print('   vf %d t=%.2fs val %.2f med-dev %.2f | LRdx %.2f resp %.2f col %.1f | Ldx %.2f Rdx %.2f Ldiff %.2f Rdiff %.2f'%(idx[j],idx[j]/90.,a[j],d[j],lr[j],rr[j],col[j],m[idx[j],3],m[idx[j],6],m[idx[j],9],m[idx[j],10]))
out('LRdx',lr,0.25); out('LRdy',ly,0.15); out('col',col,3); out('resp',rr,0.08)
# right-only change: Rdiff vs Ldiff
d=m[idx,10]-m[idx,9]; out('Rdiff-Ldiff',d,0.6)
