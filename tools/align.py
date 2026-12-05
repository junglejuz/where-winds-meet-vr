import sys; sys.path.insert(0,'/tmp/an')
from cdump import *
import difflib
from collections import defaultdict
d='/mnt/user-data/uploads/WhereWindsMeet/agent/captures/239/d12const_%d.bin'
def pairs(A,B):
    out=[]
    setsB=[set(map(bytes,r)) for a,r in B['regs']]
    used=set()
    for ai,(a,ra) in enumerate(A['regs']):
        sa=set(map(bytes,ra)); best=(-1,-1)
        for bi,sb in enumerate(setsB):
            if bi in used: continue
            o=len(sa&sb)/max(1,min(len(sa),len(sb)))
            if o>best[0]: best=(o,bi)
        if best[0]<0.3: continue
        bi=best[1]; used.add(bi); rb=B['regs'][bi][1]
        sm=difflib.SequenceMatcher(None,[bytes(x) for x in ra],[bytes(x) for x in rb],autojunk=False)
        for tag,i1,i2,j1,j2 in sm.get_opcodes():
            if tag=='replace' and i2-i1==j2-j1:
                for k in range(i2-i1): out.append((ai,i1+k,ra[i1+k],rb[j1+k]))
    return out
if __name__=='__main__':
    import pickle
    D=[load(d%i) for i in range(4)]
    P01=pairs(D[0],D[1]); P03=pairs(D[0],D[3])
    pickle.dump((P01,P03),open('pairs.pkl','wb'))
    print(len(P01),len(P03))
