import re,sys
log=sys.argv[1]
g={};a={}
for l in open(log,errors='ignore'):
    m=re.search(r'\[g@(\d+)\] GEN (\d+)',l)
    if m: g[int(m[2])]=int(m[1])
    m=re.search(r'click (\d+) arrive_ms=(\d+) ring_ms=(\d+) mix_ms=(\d+)',l)
    if m: a[int(m[1])]=(int(m[2]),int(m[3]),int(m[4]))
tot=[];gr=[]
for i in sorted(a):
    if i in g:
        d=a[i][0]-g[i]; gr.append(d); tot.append(d+a[i][1]+a[i][2])
if tot:
    s=sorted(tot[2:]) if len(tot)>4 else sorted(tot)
    print("clicks",len(tot),"guest->ring median %d ms"%sorted(gr[2:])[len(gr[2:])//2],"total(+ring+mix, excl hda) median %d p90 %d max %d ms"%(s[len(s)//2],s[int(len(s)*.9)],s[-1]))
    print("first",tot[:6],"last",tot[-4:])
