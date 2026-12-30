#!/bin/bash
# host test for src/userprogs/kapk.c on real alpine files
#
# builds kapk with the same musl line the kernel build uses, then runs index,
# check and builder on the probe files and inspects the cpio with host tools.
# negative cases must exit 1 with a "refused" line. nothing goes to /tmp.
#   PROBE=dir with APKINDEX.tar.gz and the three .apk files
#   W=scratch dir (default under imggen/tmp/setup-dl/kapk-test)
# prints PASS/FAIL per case, exit 0 only if all pass.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
SRC=$ROOT/src
PROBE=${PROBE:-$HOME/kw/imggen/tmp/setup-dl/probe}
W=${W:-$HOME/kw/imggen/tmp/setup-dl/kapk-test}
LVA=$PROBE/linux-virt-6.18.64-r0.apk
BBA=$PROBE/busybox-static-1.37.0-r30.apk
AKA=$PROBE/apk-tools-static-3.0.9-r0.apk
IDX=$PROBE/APKINDEX.tar.gz
PASS=0; FAIL=0
pass() { echo "PASS $1"; PASS=$((PASS+1)); }
fail() { echo "FAIL $1"; FAIL=$((FAIL+1)); }
# expect: run a command, it must exit 1 and say "refused" on stderr
refuse() {
    local name=$1; shift
    "$@" >"$W/o.out" 2>"$W/o.err"; local rc=$?
    if [ $rc -eq 1 ] && grep -q "kapk: refused:" "$W/o.err"; then pass "$name ($(sed 's/kapk: refused: //' "$W/o.err"))"; else fail "$name rc=$rc $(cat "$W/o.err")"; fi
}
rm -rf "$W"; mkdir -p "$W/work" "$W/x"; cd "$W" || exit 1

( cd "$SRC/userprogs" && musl-gcc -static -no-pie -O2 -Wall -Werror -o "$W/kapk.elf" kapk.c \
    -idirafter ../third_party/bearssl/inc -idirafter /usr/include ../third_party/bearssl/libbearssl.a ) \
    && pass "build (static, $(stat -c %s "$W/kapk.elf") bytes)" || { fail build; exit 1; }
K=$W/kapk.elf

# positive: index, check
"$K" index "$IDX" "$W/plan.txt" linux-virt busybox-static apk-tools-static >o.out 2>o.err \
    && [ "$(wc -l < plan.txt)" = 3 ] && grep -q '^busybox-static 1.37.0-r30 640317 Q1' plan.txt \
    && pass "index verify + plan" || fail "index: $(cat o.err)"
cp "$LVA" work/linux-virt.apk; cp "$BBA" work/busybox-static.apk; cp "$AKA" work/apk-tools-static.apk
cp plan.txt work/plan.txt
q() { grep "^$1 " plan.txt | cut -d' ' -f4; }
for p in linux-virt busybox-static apk-tools-static; do
    "$K" check "work/$p.apk" "$(q $p)" >o.out 2>o.err && pass "check $p" || fail "check $p: $(cat o.err)"
done

# positive: builder
mkdir -p kit/etc/sub; printf '#!/bin/sh\necho kurono init\n' > kit/init; chmod 755 kit/init
echo "nested file" > kit/etc/sub/note; ln -s sub/note kit/etc/note.lnk
( cd kit && tar --format=ustar --owner=0 --group=0 -cf ../kit.tar init etc )
printf 'MIRROR=http://example.invalid/alpine\n' > job.conf
"$K" builder work kit.tar job.conf out.cpio out.vmlinuz >o.out 2>o.err; rc=$?
if [ $rc -eq 0 ] && grep -q '^kapk: builder ok kv=6.18.64-0-virt cpio=[0-9]* vmlinuz=[0-9]*$' o.out; then pass "builder ok: $(cat o.out)"; else fail "builder rc=$rc $(cat o.err)"; fi

# vmlinuz equals the package's
tar -xzOf "$LVA" boot/vmlinuz-virt 2>/dev/null | cmp -s - out.vmlinuz && pass "vmlinuz == boot/vmlinuz-virt" || fail "vmlinuz differs"

# cpio is newc, uncompressed, lists the layout
cpio -itv < out.cpio > list.txt 2>cpio.err; rc=$?
[ $rc -eq 0 ] && head -c 6 out.cpio | grep -q 070701 && pass "cpio newc parses (cpio -itv)" || fail "cpio list rc=$rc $(cat cpio.err)"
want="init bin/busybox sbin/apk.static mods/order.txt mods/virtio_blk.ko mods/ext4.ko mods/virtio_net.ko mods/af_packet.ko kurono/kit/init kurono/kit/etc/sub/note kurono/kit/etc/note.lnk kurono/keys/alpine-devel@lists.alpinelinux.org-6165ee59.rsa.pub kurono/linux-virt.apk kurono/job.conf kurono/plan.txt dev/console"
want=${want/kurono\/kit\/init /}
missing=""
for f in $want dev proc sys tmp run mnt newroot bin sbin mods kurono kurono/kit kurono/keys; do
    awk '{print $NF}' list.txt | grep -qx -- "$f" || awk '{ if ($(NF-1)=="->") print $(NF-2); else print $NF }' list.txt | grep -qx -- "$f" || missing="$missing $f"
done
[ -z "$missing" ] && pass "cpio has the whole layout" || fail "cpio missing:$missing"
grep -q '^crw-------.* 5,   1 .* dev/console' list.txt && pass "dev/console is char 5:1 mode 0600" || fail "dev/console entry"
[ "$(awk '{print $NF}' list.txt | sort | uniq -d | wc -l)" = 0 ] && pass "no duplicate paths" || fail "duplicate paths"
grep -q 'init$' list.txt && awk '$NF=="init"{print $1}' list.txt | grep -q '^-rwx' && pass "init is executable" || fail "init mode"
# every dir comes before its children
python3 -I - list.txt <<'PY' && pass "parent dirs precede children" || fail "dir order"
import sys
seen=set()
for l in open(sys.argv[1]):
    p=l.split()
    if p[0].startswith("blocks") or p[-1]=="blocks": continue
    n=p[-1] if "->" not in p else p[-3]
    par=n.rpartition("/")[0]
    if par and par not in seen:
        sys.exit("parent %s missing before %s"%(par,n))
    seen.add(n)
PY

# extract (mknod of dev/console fails as non-root, that one line is allowed)
( cd x && cpio -idm --quiet < ../out.cpio 2>../cpio.err )
grep -v 'dev/console' cpio.err | grep -q . && fail "cpio extract: $(cat cpio.err)" || pass "cpio extracts"
tar -xzOf "$BBA" bin/busybox.static 2>/dev/null | cmp -s - x/bin/busybox && pass "bin/busybox == busybox.static" || fail "busybox differs"
tar -xzOf "$AKA" sbin/apk.static 2>/dev/null | cmp -s - x/sbin/apk.static && pass "sbin/apk.static matches" || fail "apk.static differs"
[ "$(stat -c %a x/bin/busybox)" = 755 ] && pass "busybox mode 0755" || fail "busybox mode"
cmp -s "$LVA" x/kurono/linux-virt.apk && cmp -s job.conf x/kurono/job.conf && cmp -s plan.txt x/kurono/plan.txt && pass "linux-virt.apk, job.conf, plan.txt verbatim" || fail "verbatim files"
cmp -s kit/init x/init && cmp -s kit/etc/sub/note x/kurono/kit/etc/sub/note && [ "$(readlink x/kurono/kit/etc/note.lnk)" = sub/note ] && pass "kit files + symlink" || fail "kit contents"
for k in 4a6a0840 5261cecb 6165ee59; do
    cmp -s "$PROBE/gl/$k.pub" "x/kurono/keys/alpine-devel@lists.alpinelinux.org-$k.rsa.pub" || fkey=1
done
[ -z "${fkey:-}" ] && pass "pinned keys written as the PEM files" || fail "keys differ"
KV=6.18.64-0-virt
MD=$(mktemp -d "$W/mod.XXXXXX"); tar -xzf "$LVA" -C "$MD" lib/modules 2>/dev/null
for m in virtio_blk ext4 virtio_net af_packet crc16 jbd2 mbcache failover net_failover; do
    f=$(find "$MD/lib/modules/$KV/kernel" -name "$m.ko.gz" | head -1)
    gzip -dc "$f" | cmp -s - "x/mods/$m.ko" || bad="${bad:-} $m"
done
[ -z "${bad:-}" ] && pass "modules == gunzip of the package's .ko.gz" || fail "module mismatch:$bad"
python3 -I - "$MD/lib/modules/$KV/modules.dep" x/mods/order.txt <<'PY' && pass "order.txt: deps first, no duplicates, roots present" || fail "order.txt"
import sys,os
dep={}
for l in open(sys.argv[1]):
    a,_,b=l.partition(":")
    base=lambda s:os.path.basename(s).replace(".ko.gz","").replace("-","_")
    dep[base(a)]=[base(x) for x in b.split()]
order=[l.strip()[:-3] for l in open(sys.argv[2]) if l.strip()]
if len(set(order))!=len(order): sys.exit("dups")
pos={m:i for i,m in enumerate(order)}
for r in ("virtio_blk","ext4","virtio_net","af_packet"):
    if r not in pos: sys.exit("missing "+r)
for m in order:
    for d in dep[m]:
        if d not in pos or pos[d]>pos[m]: sys.exit("%s before dep %s"%(m,d))
for f in os.listdir(os.path.dirname(sys.argv[2])):
    if f!="order.txt" and f[:-3] not in pos: sys.exit("stray "+f)
PY

# negative
python3 -I - "$IDX" "$W" <<'PY'
import sys,zlib
b=open(sys.argv[1],'rb').read(); w=sys.argv[2]
def split(b):
    off=0;out=[]
    while off<len(b):
        d=zlib.decompressobj(31);d.decompress(b[off:]);u=len(b)-off-len(d.unused_data);out.append((off,u));off+=u
    return out
m=split(b); o2,l2=m[1]
x=bytearray(b); x[o2+l2//2]^=1; open(w+"/idx_flip2","wb").write(x)
x=bytearray(b); x[o2+20]^=0x80; open(w+"/idx_flip2b","wb").write(x)
x=bytearray(b); x[m[0][0]+m[0][1]-9]^=1; open(w+"/idx_flip1","wb").write(x)  # crc of the sig member
open(w+"/idx_trunc","wb").write(b[:len(b)//2])
open(w+"/idx_junk","wb").write(b+b"\0\0")
PY
for f in idx_flip2 idx_flip2b idx_flip1 idx_trunc idx_junk; do
    refuse "index $f refused" "$K" index "$f" neg.plan linux-virt
done
refuse "index missing package refused" "$K" index "$IDX" neg.plan no-such-package
[ ! -e neg.plan ] && pass "no plan written on refusal" || fail "plan written despite refusal"

QB=$(q busybox-static)
refuse "check with wrong Q1" "$K" check work/busybox-static.apk "Q1AAAAAAAAAAAAAAAAAAAAAAAAAAA="
refuse "check with the other package's Q1" "$K" check work/busybox-static.apk "$(q apk-tools-static)"
refuse "check with a malformed Q1" "$K" check work/busybox-static.apk "Q1abc"
python3 -I - work/busybox-static.apk "$W" <<'PY'
import sys,zlib
b=open(sys.argv[1],'rb').read(); w=sys.argv[2]
def split(b):
    off=0;out=[]
    while off<len(b):
        d=zlib.decompressobj(31);d.decompress(b[off:]);u=len(b)-off-len(d.unused_data);out.append((off,u));off+=u
    return out
m=split(b); o3,l3=m[2]; o2,l2=m[1]
x=bytearray(b); x[o3+l3//2]^=1; open(w+"/apk_flip3","wb").write(x)
x=bytearray(b); x[o3+l3-3]^=1; open(w+"/apk_flip3crc","wb").write(x)
x=bytearray(b); x[o2+l2//2]^=1; open(w+"/apk_flip2","wb").write(x)
open(w+"/apk_trunc","wb").write(b[:len(b)-100])
open(w+"/apk_junk","wb").write(b+b"x")
PY
for f in apk_flip3 apk_flip3crc apk_flip2 apk_trunc apk_junk; do
    refuse "check $f refused" "$K" check "$f" "$QB"
done
# builder never trusts the caller: a tampered package in the workdir
mkdir -p work2; cp work/* work2/; cp apk_flip3 work2/busybox-static.apk
refuse "builder refuses a tampered busybox-static.apk" "$K" builder work2 kit.tar job.conf n.cpio n.vm
[ ! -e n.cpio ] && [ ! -e n.vm ] && pass "builder wrote nothing on refusal" || fail "builder left outputs"
cp work/busybox-static.apk work2/; sed -i 's/^busybox-static \(.*\) Q1.*/busybox-static \1 Q1AAAAAAAAAAAAAAAAAAAAAAAAAAA=/' work2/plan.txt
refuse "builder refuses a plan with a wrong checksum" "$K" builder work2 kit.tar job.conf n.cpio n.vm

# kits with hostile members
python3 -I - "$W" <<'PY'
import tarfile,io,sys
w=sys.argv[1]
def mk(name, members):
    t=tarfile.open(w+"/"+name,"w",format=tarfile.USTAR_FORMAT)
    for n,mode,data,typ,link in members:
        ti=tarfile.TarInfo(n); ti.mode=mode; ti.type=typ; ti.size=len(data) if typ==tarfile.REGTYPE else 0
        if link: ti.linkname=link
        t.addfile(ti, io.BytesIO(data) if typ==tarfile.REGTYPE else None)
    t.close()
R=tarfile.REGTYPE
init=("init",0o755,b"#!/bin/sh\n",R,None)
mk("kit_dotdot.tar",[init,("../x",0o644,b"x",R,None)])
mk("kit_dotdot2.tar",[init,("a/../../x",0o644,b"x",R,None)])
mk("kit_abs.tar",[init,("/etc/x",0o644,b"x",R,None)])
mk("kit_noinit.tar",[("etc",0o755,b"",tarfile.DIRTYPE,None),("etc/a",0o644,b"a",R,None)])
mk("kit_noexec.tar",[("init",0o644,b"#!/bin/sh\n",R,None)])
mk("kit_hard.tar",[init,("h",0o644,b"",tarfile.LNKTYPE,"init")])
mk("kit_dup.tar",[init,("a",0o644,b"1",R,None),("a",0o644,b"2",R,None)])
mk("kit_filedir.tar",[init,("a",0o644,b"1",R,None),("a/b",0o644,b"2",R,None)])
PY
for k in kit_dotdot kit_dotdot2 kit_abs kit_noinit kit_noexec kit_hard kit_dup kit_filedir; do
    refuse "builder refuses $k.tar" "$K" builder work "$k.tar" job.conf n.cpio n.vm
done
[ ! -e n.cpio ] && [ ! -e n.vm ] && pass "no outputs left by refused kits" || fail "outputs left by refused kit"
"$K" builder work nokit.tar job.conf n.cpio n.vm >/dev/null 2>&1; [ $? -eq 3 ] && pass "missing kit is an io error (exit 3)" || fail "missing kit exit code"
"$K" >/dev/null 2>&1; [ $? -eq 2 ] && pass "usage exits 2" || fail "usage exit code"

echo "----"
echo "kapk_test: $PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]
# end
