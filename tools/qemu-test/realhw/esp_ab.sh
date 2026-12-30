#!/bin/bash
# esp_ab.sh SNAP_CMD OUTDIR - the shared-ESP before/after hash rig. Runs entirely on a disk image
# under $W, never on a real disk. It checks that a shared install writes only \EFI\KURONO\ on the
# existing EFI partition, and nothing outside the new KURONO partition. Hash every partition before
# and after SNAP_CMD (the install boot), and diff all of them except the KURONO partition and the gap.
set -u
W=${W:?set W to the rig work dir}
CMD=${1:?usage: esp_ab.sh SNAP_CMD OUTDIR}
OUT=${2:?usage: esp_ab.sh SNAP_CMD OUTDIR}
KP=${KP:-5}
img=${IMG:-$W/disk.img}
H=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"

esp_off() { # n -> "lba sectors" of partition n on the image
    sgdisk -i "$1" "$img" | awk '/First sector/{s=$3} /Last sector/{e=$3} END{print s, e-s+1}'
}

copy_esp() { # n outfile
    read -r s n < <(esp_off "$1")
    [ -n "${s:-}" ] && [ -n "${n:-}" ] || return 1
    dd if="$img" of="$2" bs=512 skip="$s" count="$n" status=none
}

echo "=== 1. before"
python3 -I "$H/hashparts.py" "$img" > "$OUT/before.txt"
cat "$OUT/before.txt"
ESPS=""
for p in $(sgdisk -p "$img" | awk '$6=="EF00"{print $1}'); do ESPS="$ESPS $p"; done
echo "EFI system partitions: $ESPS"
for p in $ESPS; do copy_esp "$p" "$OUT/p$p.before"; done

echo "=== 2. install"
eval "$CMD"

echo "=== 3. after"
python3 -I "$H/hashparts.py" "$img" > "$OUT/after.txt"
# ALLOW_ESP: the ESP the shared install wrote (p6 or "6"), whose whole-partition
# hash naturally changes with the new files; its change is judged by the block
# diff in step 4, not here. own-partition mode leaves it unset.
python3 - "$OUT/before.txt" "$OUT/after.txt" "$KP" "${ALLOW_ESP:-}" <<'PY'
import re,sys
def parts(p):
    d={}
    for l in open(p):
        m=re.match(r'(p\d+)\s+.*',l)
        if m: d[m.group(1)]=l.strip()
    return d
b=parts(sys.argv[1]); a=parts(sys.argv[2]); kp='p'+sys.argv[3]
allow={kp}
if sys.argv[4]: allow.add('p'+sys.argv[4].lstrip('p'))
bad=[]
for k in sorted(set(b)|set(a), key=lambda x:int(x[1:])):
    same = b.get(k)==a.get(k)
    tag='SAME' if same else 'CHANGED'
    if not same and k in allow: tag='CHANGED (allowed)'
    print(k, tag)
    if not same and k not in allow: bad.append(k)
print('VERDICT: other partitions %s' % ('IDENTICAL' if not bad else 'DIFFER '+','.join(bad)))
PY

for p in $ESPS; do
    copy_esp "$p" "$OUT/p$p.after"
    s=$(sgdisk -i "$p" "$img" | awk '/First sector/{print $3}')
    lo=$(sudo -n losetup --find --show --offset $((s*512)) --sizelimit $(( $(esp_off $p | awk '{print $2}') *512)) -r "$img")
    echo "--- p$p fsck:"; sudo -n fsck.fat -n "$lo"; echo "fsck exit=$?"
    sudo -n losetup -d "$lo"
done

echo "=== 4. block-level ESP diff"
for p in $ESPS; do
    [ -f "$OUT/p$p.before" ] && [ -f "$OUT/p$p.after" ] || continue
    cmp -l "$OUT/p$p.before" "$OUT/p$p.after" >/dev/null && { echo "p$p: byte identical"; continue; }
    python3 - "$OUT/p$p.before" "$OUT/p$p.after" "$p" "$img" "$KP" <<'PY'
import os,struct,sys
bf,af,p,img,kp=sys.argv[1],sys.argv[2],sys.argv[3],sys.argv[4],sys.argv[5]
A=open(bf,'rb'); B=open(af,'rb')
SS=512; N=os.path.getsize(bf)//SS
def sec(f,i): f.seek(i*SS); return f.read(SS)
diff=[]
for i in range(N):
    if sec(A,i)!=sec(B,i): diff.append(i)
print('p%s: %d of %d sectors differ' % (p,len(diff),N))
# the volume's own geometry
B.seek(0); bs=sec(B,0)
bps=struct.unpack_from('<H',bs,11)[0]; spc=bs[13]; rsvd=struct.unpack_from('<H',bs,14)[0]
nfats=bs[16]; fatsz=struct.unpack_from('<I',bs,36)[0]; root=struct.unpack_from('<I',bs,44)[0]
clus=bps*spc; fat_off=rsvd*bps; data_off=(rsvd+nfats*fatsz)*bps; tot=struct.unpack_from('<I',bs,32)[0]
def fat(c):
    B.seek(fat_off+c*4); return struct.unpack('<I',B.read(4))[0]&0x0FFFFFFF
def chain(c,depth=0):
    r=[]
    while 2<=c<0x0FFFFFF8 and depth<200000:
        r.append(c); c=fat(c); depth+=1
    return r
# what sectors are legitimately ours: FAT copies, FSInfo (sector 1), the EFI and
# EFI/KURONO directory clusters, and the three loader files' cluster chains.
allow=set()
fsecs=(fatsz+ (fatsz*bps+bps-1)//bps)  # not used
for k in range(nfats):
    for s in range(rsvd+k*fatsz, rsvd+(k+1)*fatsz): allow.add(s)
allow.add(1)   # FSInfo
def dirclusters(dirclus):
    out=[]
    for c in chain(dirclus):
        base=data_off+(c-2)*clus
        for s in range(base//bps,(base+clus)//bps): out.append(s)
    return out
# find EFI and EFI/KURONO by walking the root
rootcl=chain(root)
def entries(clusters):
    es=[]
    for c in clusters:
        B.seek(data_off+(c-2)*clus); d=B.read(clus)
        for o in range(0,clus,32):
            e=d[o:o+32]
            if e[0]==0: return es
            if e[0]==0xE5 or e[11]==0x0F or (e[11]&0x08): continue
            nm=e[:11]
            first=(struct.unpack_from('<H',e,20)[0]<<16)|struct.unpack_from('<H',e,26)[0]
            es.append((nm,e[11],first))
    return es
root=[x for x in entries(rootcl)]
efi=[x for x in root if x[0]==b'EFI        ']
kurono_files=[]
if efi:
    eclus=chain(efi[0][2])
    # the EFI directory cluster changes too: the new KURONO entry is one more 32-byte record in
    # it, and a subdirectory cannot be added without that. Add the directory clusters to this set
    # as sectors, not as raw cluster numbers. Raw numbers make the EFI dir sector (3944) and the
    # KURONO dir sector (3976) read as outside.
    for s in dirclusters(efi[0][2]): allow.add(s)
    for nm,at,first in entries(eclus):
        if nm==b'KURONO     ' or nm.startswith(b'KURONO'):
            kclus=chain(first)
            for s in dirclusters(first): allow.add(s)
            for kn,ka,kf in entries(kclus):
                if ka&0x10: continue
                for c in chain(kf):
                    base=data_off+(c-2)*clus
                    for s in range(base//bps,(base+clus)//bps): allow.add(s)
for s in diff:
    if s not in allow:
        print('  OUTSIDE \\EFI\\KURONO\\: sector',s)
bad=[s for s in diff if s not in allow]
print('p%s VERDICT: every changed sector is inside \\EFI\\KURONO\\ (%s)' %
      (p, 'PASS' if not bad else 'FAIL %d outside' % len(bad)))
PY
done
