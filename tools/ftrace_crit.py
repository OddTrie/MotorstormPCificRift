import sys,collections,bisect
import os; sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'ps3recomp', 'tools'))
import ftrace_report as fr
h,names,spans=fr.load(sys.argv[1])
busy=[s for s in spans if s[0]==fr.SPU_BUSY]
ends=sorted((s[5],s) for s in busy); ek=[e for e,_ in ends]
waits=[s for s in spans if s[1]==1 and s[0] in (fr.USLEEP,fr.SYSCALL)]
flips=[s[4] for s in spans if s[0]==fr.FLIP_REQ]; nfr=len(flips)-1
by=collections.defaultdict(lambda: collections.Counter())
dur=collections.Counter(); during=collections.defaultdict(collections.Counter)
for w in waits:
    k,who,a,b,t0,t1=w
    site=b; dur[site]+=t1-t0
    i=bisect.bisect_right(ek,t1+0.05)-1
    if i>=0 and t1-ek[i]<0.3:
        s=ends[i][1]; by[site][(s[1],s[2])]+=1
    for s in busy:
        pass
# what runs during waits (img share)
spi=sorted(busy,key=lambda s:s[4])
starts=[s[4] for s in spi]
for w in waits:
    site=w[3]; t0,t1=w[4],w[5]
    j=bisect.bisect_left(starts,t0-50)
    for s in spi[j:]:
        if s[4]>t1: break
        o=min(t1,s[5])-max(t0,s[4])
        if o>0: during[site][s[2]]+=o
for site,d in dur.most_common(8):
    print(f'{site:08X} {d/nfr:5.1f} ms/frame  ended-by(spu,img): {by[site].most_common(4)}  img busy during (ms/frame): {[(i,round(v/nfr,1)) for i,v in during[site].most_common(4)]}')
