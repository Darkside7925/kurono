#!/bin/bash
# Bluetooth regression tests (btemu, QEMU and host checks).
# env: KERNEL TESTDISK BTEMU BLUEZ_DIR FWDIR DATAFS_DISK
# usage: test.sh [source|keys|bridge|ctlhang|badcfg|legacy|le|replug|keytest|policy|backoff|
#        spoof|unpaired|datafs|all]
set -u
H=$(cd "$(dirname "$0")/../../.." && pwd)
E=$H/tools/bt/emu
R=${R:-$HOME/kw/runs/hwbt}
B=$HOME/kw/hwbt-bluez
KERNEL=${KERNEL:-$H/build/kurono_base.elf}
TESTDISK=${TESTDISK:-$HOME/kw/testdisk.img}
BTEMU=${BTEMU:-$B/btemu}
BLUEZ_DIR=${BLUEZ_DIR:-$B/bluez-5.82}
FWDIR=${FWDIR:-$HOME/kw/runs/hwbt/fwbt}
SMOKE=${SMOKE:-$HOME/kw/smoke.sh}
KLDBT=${KLDBT:-$H/kld/build/btusb/kld-btusb.elf}
KLDUVC=${KLDUVC:-$H/kld/build/uvc/kld-uvc.elf}
KUISETT=${KUISETT:-$H/build/userprogs/kui_settings.elf}
UVCEMU=${UVCEMU:-$HOME/kw/hwcam-test/uvc_emul}
BT_UNPLUG_ROUNDS=${BT_UNPLUG_ROUNDS:-30}
CAM_UNPLUG_ROUNDS=${CAM_UNPLUG_ROUNDS:-30}
fails=0

say() { echo "[test] $*"; }
pass() { echo "[test] PASS $1"; }
fail() { echo "[test] FAIL $1"; fails=$((fails + 1)); }

mkfw() {
    mkdir -p "$FWDIR"
    python3 - "$FWDIR" <<'PY'
import sys, os
d = sys.argv[1]
b = bytearray(968)
b[0:3] = b"\x0e\xfc\x07"   # WRITE_BOOT_PARAMS version 0-0.0
b[10] = 0x01               # CSS RSA header 0x00010000
b[644] = 0x06
b[654] = 0x02
b[965] = 0xfc
b[966] = 0x01
open(os.path.join(d, "LG000066.BIN"), "wb").write(bytes(b))
open(os.path.join(d, "LG000067.BIN"), "wb").write(b"\x02\x00\x00")
open(os.path.join(d, "MANIFEST.TXT"), "w").write(
    "# dummy intel be200 firmware for the btemu bootloader test\n"
    "intel/ibt-0291-0291.sfi LG000066.BIN 968 " + "0" * 64 + "\n"
    "intel/ibt-0291-0291.ddc LG000067.BIN 3 " + "0" * 64 + "\n")
PY
}

prep_disk() { # tag basedisk [ui]
    local tag=$1 base=$2 ui=${3:-}
    local img=$R/bt-$tag.base.img
    cp --sparse=always "$base" "$img"
    [ -f "$KLDBT" ] && mcopy -o -i "$img@@1048576" "$KLDBT" ::KLDBT.ELF || true
    [ -n "$ui" ] && [ -f "$KUISETT" ] && mcopy -o -i "$img@@1048576" "$KUISETT" ::KUISETT.ELF
    mkfw
    mmd -i "$img@@1048576" ::FIRMWARE >/dev/null 2>&1
    mmd -i "$img@@1048576" ::FIRMWARE/BTUSB >/dev/null 2>&1
    mcopy -o -i "$img@@1048576" "$FWDIR/LG000066.BIN" ::FIRMWARE/BTUSB/LG000066.BIN
    mcopy -o -i "$img@@1048576" "$FWDIR/LG000067.BIN" ::FIRMWARE/BTUSB/LG000067.BIN
    mcopy -o -i "$img@@1048576" "$FWDIR/MANIFEST.TXT" ::FIRMWARE/BTUSB/MANIFEST.TXT
    echo "$img"
}

run_bt() { # tag secs flags disk emuargs...
    local tag=$1 secs=$2 flags=$3 disk=$4; shift 4
    local port=$((7000 + RANDOM % 1000))
    "$BTEMU" "$port" "$@" > "$B/btemu-$tag.log" 2>&1 &
    local ep=$!
    sleep 0.3
    mkdir -p "$R"
    KERNEL="$KERNEL" DISK="$disk" MEM=${MEM:-1500M} SMP=${SMP:-4} KEEP=${KEEP:-} \
      QX="-chardev socket,id=btc,host=127.0.0.1,port=$port -device usb-redir,chardev=btc,bus=xh.0 ${QXTRA:-}" \
      timeout 600 bash "$SMOKE" "$tag" "$secs" "$flags" > "$R/$tag.smoke" 2>&1
    local rc=$?
    kill $ep 2>/dev/null
    wait $ep 2>/dev/null
    local top=$HOME/kw/runs
    if [ "$R" != "$top" ]; then
        cp -f "$top/$tag.log" "$R/$tag.log" 2>/dev/null || true
        if [ -f "$top/$tag.img" ]; then
            cp --sparse=always "$top/$tag.img" "$R/$tag.img" 2>/dev/null || true
            rm -f "$top/$tag.img"
        fi
        rm -f "$top/$tag.log" "$top/$tag.iso" "$top/$tag.mon"
    fi
    return $rc
}

has() { grep -aqE "$2" "$1"; }

test_source() {
    python3 - "$H" <<'PY'
import sys,re,os
h=sys.argv[1]
def rd(p): return open(os.path.join(h,p)).read()
bad=[]
def need(name,cond):
    print("[test] source %-28s %s" % (name, "PASS" if cond else "FAIL"))
    if not cond: bad.append(name)
m=rd("kld/lx_emul/kimpl/lx_btmgr.c")
need("HIGH1 l2sec", "l2_listen" in m and "l2cap_pi(s->sk)->chan->sec_level = BT_SECURITY_MEDIUM" in m)
need("HIGH1 auth check", "classic_link_authorized" in m and "HCI_CONN_AUTH" in m and "HCI_CONN_ENCRYPT" in m and "paired_by_user" in m and 'refused %s' in m)
need("HIGH2 bondable off by default", "static void pair_bondable(bool on) { mgmt_mode(MGMT_OP_SET_BONDABLE, on ? 1 : 0); }" in m and re.search(r'strcmp\(verb, "power"\)[\s\S]{0,700}pair_clear', m) is not None and "MGMT_OP_SET_BONDABLE, 1" not in m)
need("HIGH2 pair bondable on", re.search(r'strcmp\(verb, "pair"\)[\s\S]{0,1200}pair_bondable\(true\)', m) is not None and "pair_clear" in m)
need("HIGH input eligibility gate", "input_eligible" in m and "classic_link_authorized" in m and "paired_by_user" in m and "hci_find_link_key" in m and "hci_find_ltk" in m)
need("HIGH input all paths", m.count("input_eligible(") >= 8 and "connect not-paired" in m and "le-not-encrypted" in m and "restore_keys" in m)
need("HIGH pairing target rollback", "pair_rollback_target" in m and "store_drop_target" in m and "g_pair_backup" in m and "g_pair.gen" in m)
need("HIGH reject foreign pairing", "reject_key" in m and "MGMT_OP_UNPAIR_DEVICE" in m and "MGMT_OP_DISCONNECT" in m and "MGMT_OP_PAIR_DEVICE" in m and "pairing stale" in m)
need("HIGH policy tests", "spoofed classic" in m and "spoofed le" in m and "outgoing unpaired" in m and "cancel A then pair B" in m and "forget X during" in m and "second device pairing" in m)
need("HIGH2 neg prompts", "USER_CONFIRM_NEG_REPLY" in m and "USER_PASSKEY_NEG_REPLY" in m and "PIN_CODE_NEG_REPLY" in m and "reject_key" in m)
need("LOW8 incoming timeout", "10000000000ull" in m and "bt_close(&g_in[slot].ctrl)" in m and "bt_close(&g_in[slot].intr)" in m)
b=rd("src/drivers/usb_bridge.cpp")
q=b[b.find("void UsbBridge::Queue("):b.find("// stop a cancelled endpoint")]
need("LOW7 queue barrier", ("t->status = sl.len;" in q) and ('__asm__ __volatile__("" ::: "memory")' in q) and (q.find("memory") < q.find("t->control =")))
need("MED3 teardown state", "S_REAPING" in b and "bool     releasing;" in b and "bool     configuring;" in b and "S_REAPING" in b)
need("MED4 runconfig checks", "addr & 0x0F" in b and "mps &&" in b and "seen_dci" in b and "p + 7 <= total" in b)
need("MED5 control all trbs", "trb_count" in b and "trb_matches" in b and "sl.trb_phys" in b)
need("MED5 control retries bounded", "CTL_RETRIES" in b and "CTL_TIMEOUT_ERR" in b and "StopControl" in b)
need("MED5 service slot lock", "SpinLockGuard g(g_lock)" in b and "FinishRelease" in b and "Open refuses" not in b)
need("MED5 dead state open refuse", "g_st[i].used && g_st[i].releasing && g_st[i].gid == gid" in b and "return -11" in b)
need("MED5 stop endpoint teardown", "StopEp" in b and "DropEndpoints" in b and "Stop Ep" not in b and "TRB_STOP_EP" in b and "TRB_RESET_EP" in b and "icc[0] = bits" in b)
uc=rd("src/drivers/usb.cpp")
need("MED5 stopped codes", "is_stopped_cc" in b and "CC_STOPPED" in b and "st.ctl_recover = true" in b and "ep.recover = true" in b and "nested SubmitCommand refused" in uc)
need("MED5 control recover reset", "void USB::RecoverControl" in uc and "RecoverEp(idx, 1, rt.ep0_ring" in uc and "void USB::StopControl" in uc and "TRB_TYPE(15)" in uc and "TRB_TYPE(16)" in uc)
kb=rd("src/kernel/kld_bt.cpp")
need("MED kld_bt action bounds", "bt_addr_ok" in kb and "bt_put" in kb and "char c[64]" in kb and "char c[80]" in kb and "char c[96]" in kb)
ss=rd("src/system/settings_service.cpp")
us=rd("src/net/unix_socket.cpp")
need("MED settings writer identity", "GetMessageWriter" in us and "GetPeerExe" in us and "writer_valid" in us and "writer_creds" in us and "creds_exe" in us)
need("MED settings preload/trace identity", "PreloadedByTask" in ss and "TracedByTask" in ss)
bk=rd("kld/lx_emul/kimpl/lx_btkeys.c")
need("MED ltk role store", "store_ltk(const bdaddr_t *a, u8 type, int role)" in m and "(s->ltk[i].initiator ? 1 : 0) != role" in bk and "h->role == HCI_ROLE_MASTER ? 1 : 0" in m and "lx_btkeys_ltk" in bk and "f.s.ltk[i].initiator ? 1 : 0" in bk)
need("MED legacy le emulator", "le_legacy" in rd("tools/bt/emu/btemu.c") and "enc.ltk" in rd("tools/bt/emu/le_legacy.patch") and "le_key_save" in rd("tools/bt/emu/le_legacy.patch") and "LE_SAVED_EDIV" in rd("tools/bt/emu/le_legacy.patch"))
need("MED bt sensitive actions", "peer_is_settings_app" in ss and "settings_action_allowed" in ss and "AuthorizeForPid" in ss and "GetMessageWriter" in ss and "GetPeerExe" in ss and "/system/apps/settings" in ss and all(x in ss for x in ('bt.pair','bt.confirm','bt.forget','bt.passkey','bt.pin','bt.connect','cam.set','cam.app','hw.set','hw.reset','gfx.start','gfx.remove','lg.start')))
hg=rd("kld/lx_emul/kimpl/lx_bthogp.c")
need("MED hogp slot release", "hogp_release" in hg and "lx_bthogp_drop" in hg and "lx_bthogp_drop(dis->addr.bdaddr.b)" in m)
need("MED hogp att lengths", "rsp[1] < 4 || rsp[1] > n - 2" in hg and "rsp[1] < 5 || rsp[1] > n - 2" in hg and "bad cccd reply" in hg and "w > 4 || end - p < w" in m)
need("MED disconnected reconnect", 'starts(line, "disconnected ")' in rd("src/kernel/kld_bt.cpp") and "le_retry_later" in m and "retry_at" in m and "MGMT_EV_DEVICE_DISCONNECTED" in m)
need("MED rdesc saved after auth", m.find("save_rdesc(d, desc, dlen);") > m.find("classic_link_authorized(&d->a, d->ctrl, d->intr)"))
need("MED pairing generation events", "pair_q_pop" in m and "evgen != g_pair.gen" in m and "pair_q_push" in m)
need("MED load irks always", 'struct mgmt_cp_load_irks h = {' in m and 'mgmt_cmd(MGMT_OP_LOAD_IRKS, 0, lbuf, sizeof(h) +' in m)
need("MED submit owner recheck", "State* cur = by_as(as);" in rd("src/drivers/usb_bridge.cpp") and "cur != &st || st.as != as || st.gone || st.releasing" in rd("src/drivers/usb_bridge.cpp"))
need("MED control stop before fail", "if (fail) {" in b and "done(cs, CTL_TIMEOUT_ERR, 0);" in b)
ka=rd("src/kernel/kld_auto.cpp")
need("MED bt restart policy", "bt_fast" in ka and "bt_fast >= 5" in ka and "bt_fast == 1 ? 1000u" in ka and "ContainerFailed" in ka and "ContainerStarted" in ka and "g_head = g_tail = 0" in kb)
k=rd("kld/lx_emul/kimpl/lx_btkeys.c")
need("LOW9 key broker bounds", "LX_KLD_OP_BT_KEY_READ" in k and "lx_os_file_size" not in k and "rdesc_len > sizeof(d->rdesc)" in k)
need("LOW10 dead adapter reset", "void ContainerStopped()" in kb and "g_ready = false" in kb and "g_powered = false" in kb)
need("key root file only", "g_keyfile" in kb and "StatRootFile" in kb and "WriteRootFileReplace" in kb and "g_key_mem_len" in kb and "KLD_OP_BT_KEY_READ" in rd("src/kernel/kld_broker.cpp"))
need("key admin path rule gone", "BluetoothKeyAccessDenied" not in rd("src/security/admin.cpp") and "kurono-bluetooth" not in rd("src/security/admin.cpp"))
need("key backup login class", 'BTKEYS.DAT' in rd("src/system/kbackup.cpp"))
print("[test] %s source" % ("FAIL" if bad else "PASS"))
sys.exit(1 if bad else 0)
PY
}

test_keys() {
    gcc -O2 -Wall -Wextra -I "$E/hoststub" -I "$H/kld/lx_emul/kimpl" -o "$R/bt_keys_test" "$E/keys_test.c" "$H/kld/lx_emul/kimpl/lx_btkeys.c" || return 1
    "$R/bt_keys_test" > "$R/bt_keys_test.out" 2>&1
    local rc=$?; cat "$R/bt_keys_test.out"; return $rc
}

test_bridge() { bash "$E/run_bridge_test.sh"; }

test_ctlhang() {
    local img; img=$(prep_disk ctlhang "$TESTDISK")
    KEEP=0 run_bt bt-ctlhang 45 "kurono.bttest=1" "$img" -intel -legacy -ctlhang
    local L=$R/bt-ctlhang.log
    local ok=1
    if has "$L" "USB: control transfer slot .* timeout \([5-9][0-9] ms\)|timeout \([0-9][0-9][0-9]+ ms\)"; then ok=0; fi
    has "$L" "\[bt\] key reports in the input path" || ok=0
    has "$L" "\[bt\] pointer reports in the input path" || ok=0
    has "$B/btemu-bt-ctlhang.log" "ctlhang: dropping one control request" || ok=0
    if [ $ok = 1 ]; then pass ctlhang "max timeout <= 50ms, reports ok"; else fail ctlhang; grep -aE "control transfer|key reports|pointer reports|ctlhang" "$L" | tail -12; fi
}

test_badcfg() {
    local img; img=$(prep_disk badcfg "$TESTDISK")
    run_bt bt-badcfg 45 "kurono.bttest=1" "$img" -intel -legacy -badcfg
    local L=$R/bt-badcfg.log ok=1
    has "$L" "\[usbbr\] config 1, 4 endpoints ready" || ok=0
    has "$L" "\[bt\] key reports in the input path" || ok=0
    has "$L" "\[bt\] pointer reports in the input path" || ok=0
    if [ $ok = 1 ]; then pass badcfg; else fail badcfg; grep -aE "usbbr|\[bt\]|hci0" "$L" | tail -20; fi
}

test_legacy() {
    local img; img=$(prep_disk legacy "$TESTDISK")
    run_bt bt-legacy 45 "kurono.bttest=1" "$img" -intel -legacy
    local L=$R/bt-legacy.log ok=1
    has "$L" "\[bt\] paired " || ok=0
    has "$L" "\[bt\] connected " || ok=0
    has "$L" "\[bt\] key reports in the input path" || ok=0
    has "$L" "\[bt\] pointer reports in the input path" || ok=0
    if [ $ok = 1 ]; then pass legacy; else fail legacy; fi
}

test_le() {
    local img; img=$(prep_disk le "$TESTDISK")
    run_bt bt-le 45 "kurono.bttest=1" "$img" -intel -le
    local L=$R/bt-le.log ok=1
    has "$L" "\[bt\] key ltk " || ok=0
    has "$L" "\[bt\] key reports in the input path" || ok=0
    has "$L" "\[bt\] pointer reports in the input path" || ok=0
    if [ $ok = 1 ]; then pass le; else fail le; fi
}

test_lelegacy() {
    local img; img=$(prep_disk lelegacy "$TESTDISK")
    local L=$R/bt-lelegacy.log ok=1
    export BTEMU_LE_KEY=$R/btemu-lelegacy.key
    rm -f "$BTEMU_LE_KEY"
    KEEP=1 run_bt bt-lelegacy 55 "kurono.bttest=1" "$img" -intel -le-legacy
    has "$L" "\[bt\] paired " || ok=0
    [ "$(grep -ac "\[bt\] key ltk " "$L")" -ge 2 ] || ok=0
    has "$L" "\[bt\] connected " || ok=0
    has "$L" "\[bt\] key reports in the input path" || ok=0
    has "$L" "\[bt\] pointer reports in the input path" || ok=0
    if [ -f "$R/bt-lelegacy.img" ]; then
        cp --sparse=always "$R/bt-lelegacy.img" "$img"
        run_bt bt-lelegacy2 55 "" "$img" -intel -le-legacy
        local L2=$R/bt-lelegacy2.log
        has "$L2" "\[bt\] loaded keys link=0 ltk=2" || ok=0
        has "$L2" "\[bt\] reconnect 00:AA:01:01:00:01" || ok=0
        has "$L2" "\[bt\] connected 00:AA:01:01:00:01" || ok=0
        has "$L2" "\[bt\] key reports in the input path" || ok=0
    else
        ok=0
    fi
    unset BTEMU_LE_KEY
    if [ $ok = 1 ]; then pass lelegacy; else fail lelegacy; grep -aE "\[bt\]|btmgr|SMP|pair|key" "$L" $R/bt-lelegacy2.log "$B/btemu-bt-lelegacy.log" "$B/btemu-bt-lelegacy2.log" 2>/dev/null | tail -60; fi
}

test_replug() {
    local img; img=$(prep_disk replug "$TESTDISK")
    run_bt bt-replug 75 "kurono.bttest=1" "$img" -intel -legacy -replug=5000
    local L=$R/bt-replug.log ok=1
    has "$L" "\[kld-auto\] btusb stopped; waiting for a dongle" || ok=0
    has "$L" "\[kld-auto\] btusb dongle back; restarting" || ok=0
    has "$L" "\[bt\] loaded keys link=1" || ok=0
    has "$L" "\[bt\] reconnect 00:AA:01:01:00:01" || ok=0
    local c; c=$(grep -ac "\[bt\] connected 00:AA:01:01:00:01" "$L")
    [ "$c" -ge 2 ] || ok=0
    has "$L" "\[bt\] first pointer move" || ok=0
    if [ $ok = 1 ]; then pass replug; else fail replug; fi
}

test_keytest() {
    local img; img=$(prep_disk keytest "$TESTDISK")
    KEEP=1 run_bt bt-key1 55 "kurono.bttest=1" "$img" -intel -legacy
    [ -f "$R/bt-key1.img" ] || { fail keytest; return; }
    cp --sparse=always "$R/bt-key1.img" "$img"
    run_bt bt-key2 45 "kurono.btkeytest=1" "$img" -intel -legacy
    local L=$R/bt-key2.log ok=1
    has "$L" "\[btkeytest\] PASS" || ok=0
    has "$L" "\[btkeytest\] old path gone errno=2" || ok=0
    has "$L" "\[btkeytest\] walk dirs=[0-9]+ files=[0-9]+ hits=0" || ok=0
    has "$L" "\[bt\] loaded keys link=1" || ok=0
    if [ $ok = 1 ]; then pass keytest; else fail keytest; grep -aE "btkeytest|loaded keys|key hit" "$L" | tail -20; fi
}

test_policy() {
    local img; img=$(prep_disk policy "$TESTDISK")
    run_bt bt-policy 35 "kurono.bttest=policy" "$img" -intel -legacy -noreports
    local L=$R/bt-policy.log ok=1
    has "$L" "\[btpolicy\] ALL PASS" || ok=0
    has "$L" "\[btpolicy\] PASS spoofed classic" || ok=0
    has "$L" "\[btpolicy\] PASS spoofed le" || ok=0
    has "$L" "\[btpolicy\] PASS outgoing unpaired" || ok=0
    has "$L" "\[btpolicy\] PASS cancel A then pair B" || ok=0
    has "$L" "\[btpolicy\] PASS forget X during" || ok=0
    has "$L" "\[btpolicy\] PASS second device pairing" || ok=0
    if [ $ok = 1 ]; then pass policy; else fail policy; grep -aE "btpolicy" "$L" | tail -20; fi
}

test_offon() {
    local img; img=$(prep_disk offon "$TESTDISK")
    run_bt bt-offon 240 "kurono.bttest=offon" "$img" -intel -legacy -noreports
    local L=$R/bt-offon.log ok=1
    has "$L" "\[usbpoll\] offon cycles=30 max_gap_ms=[0-9]+ PASS" || ok=0
    has "$L" "USB: command timeout" && ok=0
    if [ $ok = 1 ]; then pass offon; else fail offon; grep -aE "usbpoll|command timeout|BTTEST|offon" "$L" | tail -20; fi
}

test_backoff() {
    local img; img=$(prep_disk backoff "$TESTDISK")
    run_bt bt-backoff 40 "kurono.faultinject=kld:btusb:exit0" "$img" -intel -legacy -noreports
    local L=$R/bt-backoff.log ok=1
    has "$L" "\[kld\] faultinject: exit0 now" || ok=0
    has "$L" "\[kld-auto\] btusb exited with a dongle; restart in 1 s" || ok=0
    local c; c=$(grep -ac "\[kld-auto\] launching /usr/bin/kld-btusb" "$L")
    [ "$c" -ge 2 ] || ok=0
    if [ $ok = 1 ]; then pass backoff; else fail backoff; grep -aE "faultinject|btusb exited|launching /usr/bin/kld-btusb|btusb stopped|giving up" "$L" | tail -20; fi
}

test_giveup() {
    local img; img=$(prep_disk giveup "$TESTDISK")
    run_bt bt-giveup 180 "kurono.faultinject=kld:btusb:exit0" "$img" -intel -legacy -noreports
    local L=$R/bt-giveup.log ok=1
    has "$L" "\[kld-auto\] btusb stopped 5 times; giving up" || ok=0
    has "$L" "\[kld-auto\] btusb exited with a dongle; restart in 30 s" || ok=0
    local c; c=$(grep -ac "\[kld-auto\] launching /usr/bin/kld-btusb" "$L")
    [ "$c" -ge 5 ] || ok=0
    if [ $ok = 1 ]; then pass giveup; else fail giveup; grep -aE "faultinject|btusb exited|launching /usr/bin/kld-btusb|btusb stopped|giving up" "$L" | tail -30; fi
}

test_spoof() {
    local img; img=$(prep_disk spoof "$TESTDISK")
    run_bt bt-spoof 35 "kurono.kld.sup=0" "$img" -intel -legacy -incoming=1500 -noreports
    local L=$R/bt-spoof.log ok=1
    has "$L" "\[bt\] authfail " || ok=0
    has "$L" "\[bt\] connected " && ok=0
    if [ $ok = 1 ]; then pass spoof; else fail spoof; grep -aE "refused|connected|incoming|acl" "$L" "$B/btemu-bt-spoof.log" | tail -20; fi
}

test_unpaired() {
    local img; img=$(prep_disk unpaired "$TESTDISK")
    run_bt bt-unpaired 40 "kurono.bttest=2" "$img" -intel -legacy -noreports
    local L=$R/bt-unpaired.log ok=1
    has "$L" "\[bt\] failed .* connect not-paired" || ok=0
    has "$L" "\[bt\] connected " && ok=0
    if [ $ok = 1 ]; then pass unpaired; else fail unpaired; grep -aE "connect|connected|failed|pairing|found" "$L" | tail -20; fi
}

test_auth() {
    local img; img=$(prep_disk btauth "$TESTDISK" ui)
    run_bt bt-auth 60 "kurono.btauthtest=1 kurono.ksa.timeout=1" "$img" -intel -legacy -noreports
    local L=$R/bt-auth.log ok=1 a
    has "$L" "\[btauthtest\] inherited after exec bt.forget rc=0" || ok=0
    for a in bt.pair bt.confirm bt.forget bt.passkey bt.pin bt.connect cam.set cam.app hw.set hw.reset gfx.start gfx.remove lg.start; do
        has "$L" "\[btauthtest\] direct $a rc=0" || ok=0
    done
    for a in hw.set hw.reset gfx.start gfx.remove lg.start; do
        has "$L" "\[btauthprobe\] $a rc=1" || ok=0
    done
    has "$L" "\[btauthtest\] settings allowed probe five actions rc=1" || ok=0
    has "$L" "\[btauthtest\] preload settings probe five actions rc=0" || ok=0
    has "$L" "\[btauthtest\] PASS" || ok=0
    if [ $ok = 1 ]; then pass auth; else fail auth; grep -aE "btauthtest|admin.*denied|admin.*prompt" "$L" | tail -30; fi
}

test_sleep() {
    local img; img=$(prep_disk sleep "$TESTDISK")
    run_bt bt-sleep 80 "kurono.bttest=1" "$img" -intel -le-legacy -sleep=2500 -wake=2000 -cycles=1
    local L=$R/bt-sleep.log ok=1
    has "$L" "\[bt\] paired " || ok=0
    has "$L" "\[bt\] disconnected 00:AA:01:01:00:01" || ok=0
    [ "$(grep -ac "\[bt\] connected 00:AA:01:01:00:01" "$L")" -ge 2 ] || ok=0
    [ "$(grep -ac "\[bt\] key reports in the input path" "$L")" -ge 2 ] || ok=0
    has "$B/btemu-bt-sleep.log" "peer: sleeping" || ok=0
    has "$B/btemu-bt-sleep.log" "peer: waking" || ok=0
    if [ $ok = 1 ]; then pass sleep; else fail sleep; grep -aE "\[bt\]|sleep|wake|connected|disconnected|key report|attfail|failed|refused" "$L" "$B/btemu-bt-sleep.log" | tail -60; fi
}

test_leloop() {
    local img; img=$(prep_disk leloop "$TESTDISK")
    run_bt bt-leloop 90 "kurono.bttest=1" "$img" -intel -le-legacy -sleep=1500 -wake=500 -cycles=10
    local L=$R/bt-leloop.log ok=1
    [ "$(grep -ac "\[bt\] disconnected 00:AA:01:01:00:01" "$L")" -ge 10 ] || ok=0
    [ "$(grep -ac "\[bt\] connected 00:AA:01:01:00:01" "$L")" -ge 11 ] || ok=0
    has "$L" "\[bt\] key reports in the input path" || ok=0
    has "$L" "failed 00:AA:01:01:00:01 hogp" && ok=0
    if [ $ok = 1 ]; then pass leloop; else fail leloop; grep -aE "\[bt\] (connected|disconnected|input|failed|refused|key reports)|sleep|wake|failed hogp" "$L" "$B/btemu-bt-leloop.log" | tail -80; fi
}

test_badatt() {
    local mode img L ok=1
    for mode in zero short; do
        img=$(prep_disk "badatt-$mode" "$TESTDISK")
        run_bt "bt-badatt-$mode" 40 "kurono.bttest=1" "$img" -intel -le-legacy "-badatt=$mode"
        L=$R/bt-badatt-$mode.log
        has "$L" "\[hogp\] bad hid service reply" || ok=0
        has "$L" "\[bt\] failed 00:AA:01:01:00:01 hogp" || ok=0
        has "$L" "\[bt\] connected 00:AA:01:01:00:01" && ok=0
    done
    if [ $ok = 1 ]; then pass badatt; else fail badatt; grep -aE "\[hogp\]|\[bt\] (paired|failed|connected|input)" "$R/bt-badatt-"*.log | tail -40; fi
}

test_datafs() {
    local base=${DATAFS_DISK:-$R/bt-datafs.img}
    if [ ! -f "$base" ]; then
        (cd "$H" && DEVKIT=0 PARTSZ_MB=256 DATA_MB=256 bash tools/datafs/mkdisk.sh "$base" nvme datafs) || { fail datafs; return; }
    fi
    local img; img=$(prep_disk datafs "$base")
    KEEP=1 run_bt bt-dfs1 55 "kurono.bttest=1" "$img" -intel -legacy
    [ -f "$R/bt-dfs1.img" ] || { fail datafs; return; }
    cp --sparse=always "$R/bt-dfs1.img" "$img"
    KERNEL="$KERNEL" DISK="$img" KEEP=0 MEM=${MEM:-1500M} SMP=${SMP:-4} \
      timeout 400 bash "$SMOKE" bt-dfs2 35 "kurono.btkeytest=1" > "$R/bt-dfs2.smoke" 2>&1
    local top=$HOME/kw/runs
    if [ "$R" != "$top" ]; then
        cp -f "$top/bt-dfs2.log" "$R/bt-dfs2.log" 2>/dev/null || true
        rm -f "$top/bt-dfs2.log" "$top/bt-dfs2.iso" "$top/bt-dfs2.mon"
    fi
    local L=$R/bt-dfs2.log ok=1
    has "$L" "\[datafs\] mounted /home" || ok=0
    has "$L" "\[btkeytest\] PASS" || ok=0
    if [ $ok = 1 ]; then pass datafs; else fail datafs; grep -aE "datafs|btkeytest" "$L" | tail -20; fi
}


test_ui() {
    local img; img=$(prep_disk ui "$TESTDISK" ui)
    local tag=bt-ui port=$((7000 + RANDOM % 1000))
    local top=$HOME/kw/runs
    local log=$top/$tag.log mon=$top/$tag.mon qmp=$top/$tag.qmp
    rm -f "$log" "$mon" "$qmp"
    "$BTEMU" "$port" -intel -legacy -noreports > "$B/btemu-$tag.log" 2>&1 &
    local ep=$!
    sleep 0.3
    KERNEL="$KERNEL" DISK="$img" MEM=${MEM:-1500M} SMP=${SMP:-4} \
      QX="-chardev socket,id=btc,host=127.0.0.1,port=$port -device usb-redir,chardev=btc,bus=xh.0 -qmp unix:$qmp,server,nowait" \
      timeout 420 bash "$SMOKE" "$tag" 90 "kurono.gui.run=settings+bluetooth" > "$R/$tag.smoke" 2>&1 &
    local sp=$!
    sleep 1
    python3 "$E/ui_drive.py" "$log" "$mon" "$qmp" "$tag" > "$R/$tag.ui" 2>&1
    local rc=$?
    wait $sp 2>/dev/null
    kill $ep 2>/dev/null; wait $ep 2>/dev/null
    if [ "$R" != "$top" ]; then
        cp -f "$log" "$R/$tag.log" 2>/dev/null || true
        rm -f "$log" "$top/$tag.iso" "$top/$tag.img"
    fi
    if [ $rc = 0 ]; then
        pass ui
    else
        fail ui; tail -15 "$R/$tag.ui"
    fi
    grep -a "\[ui\]" "$R/$tag.ui" | tail -12
}

test_kill20() {
    local R=$HOME/kw/runs/hwbt
    mkdir -p "$R"
    local img; img=$(prep_disk kill20 "$TESTDISK")
    STOP_RX='\[btkill\] slots_start=.*fail=0 PASS' STOP_GRACE=2 \
        run_bt bt-kill20 180 "kurono.bttest=kill20" "$img" -intel -legacy
    local L=$R/bt-kill20.log ok=1
    has "$L" "\[btkill\] slots_start=5 slots_end=5 fail=0 PASS" || ok=0
    [ "$(grep -ac "\[btkill\] round=.*bytes_changed=0.*PASS" "$L")" -eq 20 ] || ok=0
    has "$L" "USB: command timeout" && ok=0
    if [ $ok = 1 ]; then pass kill20; else fail kill20; grep -aE "\[btkill\]|USB: command timeout" "$L" | tail -30; fi

    local imgn; imgn=$(prep_disk kill20nostop "$TESTDISK")
    STOP_RX='\[btkill\] slots_start=.*fail=20 FAIL' STOP_GRACE=2 \
        run_bt bt-kill20-nostop 180 "kurono.bttest=kill20 kurono.bttest.nostop=1" "$imgn" -intel -legacy
    local N=$R/bt-kill20-nostop.log okn=1
    has "$N" "\[btkill\] slots_start=5 slots_end=5 fail=20 FAIL" || okn=0
    has "$N" "endpoints_stopped=0" || okn=0
    has "$N" "bytes_changed=0" && okn=0
    if [ $okn = 1 ]; then pass kill20-nostop; else fail kill20-nostop; grep -aE "\[btkill\]" "$N" | tail -25; fi
}

test_unplug() {
    local R=$HOME/kw/runs/hwbt
    local top=$HOME/kw/runs
    local tag=bt-unplug
    mkdir -p "$R"
    local img=$R/$tag.base.img
    cp --sparse=always "$TESTDISK" "$img"
    [ -f "$KLDBT" ] && mcopy -o -i "$img@@1048576" "$KLDBT" ::KLDBT.ELF || true
    [ -f "$KLDUVC" ] && mcopy -o -i "$img@@1048576" "$KLDUVC" ::KLDUVC.ELF || true
    mkfw
    mmd -i "$img@@1048576" ::FIRMWARE >/dev/null 2>&1 || true
    mmd -i "$img@@1048576" ::FIRMWARE/BTUSB >/dev/null 2>&1 || true
    mcopy -o -i "$img@@1048576" "$FWDIR/LG000066.BIN" ::FIRMWARE/BTUSB/LG000066.BIN
    mcopy -o -i "$img@@1048576" "$FWDIR/LG000067.BIN" ::FIRMWARE/BTUSB/LG000067.BIN
    mcopy -o -i "$img@@1048576" "$FWDIR/MANIFEST.TXT" ::FIRMWARE/BTUSB/MANIFEST.TXT
    if [ ! -x "$UVCEMU" ]; then
        UVCEMU=$R/uvc_emul
        cc -O2 -Wall "$E/../../camera/uvc_emul.c" -o "$UVCEMU" -lusbredirparser || { fail unplug; return; }
    fi
    local bp=$((20000 + RANDOM % 10000)) cp=$((32000 + RANDOM % 10000))
    rm -f "$top/$tag.log" "$top/$tag.qmp" "$top/$tag.iso" "$top/$tag.img" "$top/$tag.mon"
    rm -f "$R/$tag.btemu.log" "$R/$tag.uvc.log" "$R/$tag.smoke" "$R/$tag.drive"
    "$BTEMU" "$bp" -intel -legacy > "$R/$tag.btemu.log" 2>&1 & local ep1=$!
    "$UVCEMU" "$cp" > "$R/$tag.uvc.log" 2>&1 & local ep2=$!
    sleep 0.4
    KERNEL="$KERNEL" DISK="$img" MEM=${MEM:-2048M} SMP=${SMP:-4} \
      QX="-device qemu-xhci,id=xh2 -chardev socket,id=btc,host=127.0.0.1,port=$bp -device usb-redir,id=btdev,chardev=btc,bus=xh2.0 -chardev socket,id=camc,host=127.0.0.1,port=$cp -device usb-redir,id=camdev,chardev=camc,bus=xh2.0 -qmp unix:$top/$tag.qmp,server,nowait" \
      timeout 360 bash "$SMOKE" "$tag" 340 "kurono.usbbr.trace=1 kurono.camera=1 kurono.cam.usb=1234:5678" > "$R/$tag.smoke" 2>&1 &
    local sp=$!
    python3 "$E/unplug_drive.py" "$top/$tag.qmp" "$top/$tag.log" "$BTEMU" "$UVCEMU" "$R" "$tag" \
        "$BT_UNPLUG_ROUNDS" "$CAM_UNPLUG_ROUNDS" "$bp" "$cp" > "$R/$tag.drive" 2>&1
    local drc=$?
    wait $sp 2>/dev/null
    kill $ep1 $ep2 2>/dev/null; wait $ep1 $ep2 2>/dev/null
    cp -f "$top/$tag.log" "$R/$tag.log" 2>/dev/null || true
    rm -f "$top/$tag.log" "$top/$tag.qmp" "$top/$tag.iso" "$top/$tag.img" "$top/$tag.mon"
    rm -f "$img"
    local ok=1
    [ $drc = 0 ] || ok=0
    grep -aq "\[unplug\] PASS" "$R/$tag.drive" || ok=0
    has "$R/$tag.log" "open failed -16" && ok=0
    if [ $ok = 1 ]; then pass unplug; else fail unplug; tail -30 "$R/$tag.drive"; fi
    grep -aE "\[unplug\]|open failed -16|PANIC|KBUG" "$R/$tag.log" "$R/$tag.drive" 2>/dev/null | tail -10
}

all_host() { echo "== source"; test_source || fails=$((fails+1)); echo "== keys"; test_keys || fails=$((fails+1)); echo "== bridge"; test_bridge || fails=$((fails+1)); }
case "${1:-all}" in
  source) test_source ;;
  keys) test_keys ;;
  bridge) test_bridge || fails=$((fails+1)) ;;
  ctlhang) test_ctlhang ;;
  badcfg) test_badcfg ;;
  legacy) test_legacy ;;
  le) test_le ;;
  lelegacy) test_lelegacy ;;
  replug) test_replug ;;
  keytest) test_keytest ;;
  policy) test_policy ;;
  backoff) test_backoff ;;
  giveup) test_giveup ;;
  offon) test_offon ;;
  spoof) test_spoof ;;
  unpaired) test_unpaired ;;
  datafs) test_datafs ;;
  ui) test_ui ;;
  all) all_host; test_ctlhang; test_badcfg; test_legacy; test_le; test_replug; test_keytest; test_policy; test_backoff; test_spoof; test_unpaired; test_auth; test_datafs; test_ui ;;
  auth) test_auth ;;
  sleep) test_sleep ;;
  leloop) test_leloop ;;
  badatt) test_badatt ;;
  kill20) test_kill20 ;;
  unplug) test_unplug ;;
  *) echo "usage: $0 [source|keys|bridge|ctlhang|badcfg|legacy|le|replug|keytest|policy|backoff|giveup|offon|lelegacy|spoof|unpaired|auth|sleep|leloop|badatt|datafs|ui|kill20|unplug|all]"; exit 2 ;;
esac
[ "$fails" = 0 ] && { echo "[test] ALL PASS"; exit 0; } || { echo "[test] FAILURES $fails"; exit 1; }
