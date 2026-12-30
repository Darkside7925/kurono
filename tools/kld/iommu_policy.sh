#!/bin/bash
# IOMMU policy proof on QEMU: four boots in two pairs (at most two VMs at once)
# plus the i915/nouveau refusal pair when no IOMMU is present.
#
#   default no iommu:  virtio_net runs unprotected, carries DHCP + HTTP, and
#                      the log carries exactly one unprotected notice per path
#   strict no iommu:   virtio_net is left off, the native e1000 carries traffic
#   intel-iommu q35:   virtio_net is confined in a domain, no notice
#   amd-iommu q35:     virtio_net is confined in a domain, no notice
#   i915 model:        refused (bar_policy needs an iommu), desktop keeps drawing
#   nouveau gb205:     refused (same reason), desktop keeps drawing
#
# env: KERNEL default build/kurono_base.elf, DISK default $HOME/kw/runs/iommu_policy_kld.img
#      SMOKE default $HOME/kw/smoke.sh, QEMU_GB205 auto-detected, KLD_HTTP_PORT optional
# PASS or FAIL per line; logs kept as $HOME/kw/runs/iomp_<name>.log.
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
RUNS=${RUNS:-$HOME/kw/runs}
SMOKE=${SMOKE:-$HOME/kw/smoke.sh}
KERNEL=${KERNEL:-$ROOT/build/kurono_base.elf}
DISK=${DISK:-$RUNS/iommu_policy_kld.img}
WORK=${IOMMU_POLICY_WORK:-$RUNS/iommu_policy_$$}
HTTP_DIR="$WORK/http"
STAMP=$$

find_gb205() {
    if [ -n "${QEMU_GB205:-}" ] && "$QEMU_GB205" -device help 2>/dev/null | grep -q gb205; then return 0; fi
    for q in $HOME/kw/qemu-src/hwnv3/build/qemu-system-x86_64 \
             $HOME/kw/qemu-src/hwnv2/build/qemu-system-x86_64 \
             $HOME/kw/qemu-src/hwnv/build/qemu-system-x86_64 \
             $HOME/kw/qemu-src/qemu-10.0.13/build/qemu-system-x86_64; do
        if [ -x "$q" ] && "$q" -device help 2>/dev/null | grep -q gb205; then
            QEMU_GB205=$q
            return 0
        fi
    done
    return 1
}

cleanup() {
    [ -n "${HTTP_PID:-}" ] && kill "$HTTP_PID" 2>/dev/null
    rm -f "$HTTP_PID" 2>/dev/null
    for n in def strict intel amd i915 nv; do
        rm -f "$RUNS/iomp_${n}.img" "$RUNS/iomp_${n}.iso" "$RUNS/iomp_${n}.mon"
    done
    rm -rf "$WORK"
    wait 2>/dev/null
}
trap cleanup EXIT

[ -x "$SMOKE" ] || { echo "iommu_policy: FAIL setup: SMOKE $SMOKE not executable" >&2; exit 1; }
[ -f "$KERNEL" ] || { echo "iommu_policy: FAIL setup: KERNEL $KERNEL missing" >&2; exit 1; }
[ -f "$DISK" ]   || { echo "iommu_policy: FAIL setup: DISK $DISK missing" >&2; exit 1; }
command -v python3 >/dev/null || { echo "iommu_policy: FAIL setup: python3 missing" >&2; exit 1; }
find_gb205 || echo "iommu_policy: WARN no qemu with gb205 found; nouveau leg will FAIL" >&2

mkdir -p "$WORK" "$HTTP_DIR"
printf 'hello from kurono kld regression\n' > "$HTTP_DIR/hello.txt"

PORT=${KLD_HTTP_PORT:-18440}
for _ in $(seq 1 200); do
    if ! (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null; then break; fi
    exec 3>&-
    PORT=$((PORT + 1))
done
( cd "$HTTP_DIR" && exec python3 -m http.server "$PORT" --bind 0.0.0.0 >"$HTTP_DIR/server.log" 2>&1 ) &
HTTP_PID=$!
ready=0
for _ in $(seq 1 50); do
    if (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null; then exec 3>&-; ready=1; break; fi
    sleep 0.1
done
[ "$ready" = 1 ] || { echo "iommu_policy: FAIL setup: host http server did not start on $PORT" >&2; cat "$HTTP_DIR/server.log" >&2; exit 1; }

NETQX="-netdev user,id=n1 -device virtio-net-pci,netdev=n1,disable-legacy=on,iommu_platform=on"
FLAGS_COMMON="kurono.kld=auto kurono.touchpad=0 kurono.battery=0 kurono.sched=2"

run_boot() {
    name=$1 secs=$2 flags=$3 qx=$4 stop=$5
    tag="iomp_${name}"
    rm -f "$RUNS/$tag.log" "$RUNS/$tag.out" "$RUNS/$tag.img" "$RUNS/$tag.iso" "$RUNS/$tag.mon"
    timeout -k 5 180 env VM_SLOTS=2 KERNEL="$KERNEL" DISK="$DISK" SMP=4 MEM=3G \
        QX="$qx" STOP_RX="$stop" STOP_GRACE=4 \
        "$SMOKE" "$tag" "$secs" "$flags" >"$RUNS/$tag.out" 2>&1
    echo $? > "$WORK/${name}.rc"
}

run_boot_nv() {
    tag="iomp_nv"
    rm -f "$RUNS/$tag.log" "$RUNS/$tag.out" "$RUNS/$tag.img" "$RUNS/$tag.iso" "$RUNS/$tag.mon"
    if [ -z "${QEMU_GB205:-}" ]; then echo 127 > "$WORK/nv.rc"; return; fi
    timeout -k 5 180 env PATH="$(dirname "$QEMU_GB205"):$PATH" VM_SLOTS=2 \
        KERNEL="$KERNEL" DISK="$DISK" SMP=4 MEM=3G QX="-device gb205" \
        STOP_RX='\[bootanim\] done|KURONO KERNEL PANIC' STOP_GRACE=4 \
        "$SMOKE" "$tag" 20 "$FLAGS_COMMON kurono.kld.nvidia=1" >"$RUNS/$tag.out" 2>&1
    echo $? > "$WORK/nv.rc"
}

write_result() {
    name=$1 label=$2 ok=$3 why=${4:-}
    if [ "$ok" = 1 ]; then
        echo "${label}: PASS" > "$WORK/result_$name"
    else
        echo "${label}: FAIL ${why}" > "$WORK/result_$name"
    fi
}

check_main() {
    name=$1 label=$2 mode=$3
    log="$RUNS/iomp_${name}.log"
    why=""
    miss() { [ -z "$why" ] && why="$1"; }   # first failure is the reported reason
    need() { grep -aqE "$2" "$log" || miss "missing $1"; }
    forbid() { grep -aqE "$2" "$log" && miss "unexpected $1"; }
    if [ ! -f "$log" ] || [ ! -s "$log" ]; then
        write_result "$name" "$label" 0 "no log (DID NOT RUN)"
        return
    fi
    forbid "panic" 'KURONO KERNEL PANIC|StopCode|PANIC!'
    need "desktop gui" '\[gui\] [0-9]+ frames'
    case "$mode" in
    def)
        need "virtio_net started" '\[kld-auto\] 1af4:1041 at [0-9a-fA-F:.]+ -> virtio_net \(started\)'
        need "kld container backend" '\[kldnet\] eth0 backend = KLD container'
        need "dhcp lease" '\[dhcp\] lease bound'
        need "nettest done" '\[nettest\] DONE'
        need "http body" 'hello from kurono kld regression'
        need "kld unprotected notice" '\[kld-auto\] drivers run without dma protection: needs VT-d'
        need "broker unprotected notice" '\[kldb\] no dma protection for [0-9a-fA-F:.]+'
        [ "$(grep -acE '\[kld-auto\] drivers run without dma protection' "$log")" = 1 ] || miss "kld notice count != 1"
        [ "$(grep -acE '\[kldb\] no dma protection for' "$log")" = 1 ] || miss "broker notice count != 1"
        forbid "bar_policy refusal" 'bar_policy family needs'
        ;;
    strict)
        need "strict left off" '\[kld-auto\] no device goes to a container: needs VT-d'
        need "virtio_net left off" '\[kld-auto\] 1af4:1041 at [0-9a-fA-F:.]+ -> virtio_net \(left off: needs VT-d'
        need "no container" '\[kld-auto\] no container started'
        need "native dhcp" '\[dhcp\] lease bound'
        need "native nettest done" '\[nettest\] DONE'
        need "native http body" 'hello from kurono kld regression'
        forbid "container launch" 'launching /usr/bin/kld-virtio_net'
        forbid "kld notice" '\[kld-auto\] drivers run without dma protection'
        forbid "broker notice" '\[kldb\] no dma protection for'
        forbid "bar_policy refusal" 'bar_policy family needs'
        ;;
    intel)
        need "vt-d on" '\[kld-iommu\] vt-d on:'
        need "virtio_net domain" '\[kld-iommu\] domain [0-9]+ for virtio_net'
        need "grant" '\[kldb\] granted [0-9a-fA-F:.]+ to pid'
        need "kld container backend" '\[kldnet\] eth0 backend = KLD container'
        need "dhcp lease" '\[dhcp\] lease bound'
        need "nettest done" '\[nettest\] DONE'
        need "http body" 'hello from kurono kld regression'
        forbid "kld notice" '\[kld-auto\] drivers run without dma protection'
        forbid "broker notice" '\[kldb\] no dma protection for'
        forbid "bar_policy refusal" 'bar_policy family needs'
        ;;
    amd)
        need "amd-vi on" '\[kld-iommu\] amd-vi unit 0 on:'
        need "virtio_net domain" '\[kld-iommu\] domain [0-9]+ for virtio_net'
        need "grant" '\[kldb\] granted [0-9a-fA-F:.]+ to pid'
        need "kld container serving" '\[kld\] driver is live; container serving'
        need "dhcp lease" '\[dhcp\] lease bound'
        need "desktop ready" '\[bootanim\] done'
        forbid "kld notice" '\[kld-auto\] drivers run without dma protection'
        forbid "broker notice" '\[kldb\] no dma protection for'
        forbid "bar_policy refusal" 'bar_policy family needs'
        ;;
    refusal)
        need "bar_policy refusal" '\[kldb\] refused [0-9a-fA-F:.]+: bar_policy family needs an active iommu domain and EnsureOn failed'
        need "desktop ready" '\[bootanim\] done'
        forbid "kld notice" '\[kld-auto\] drivers run without dma protection'
        forbid "broker notice" '\[kldb\] no dma protection for'
        forbid "drm device" 'probe left a drm device|/dev/dri serving'
        ;;
    esac
    if [ -n "$why" ]; then write_result "$name" "$label" 0 "$why"; else write_result "$name" "$label" 1; fi
}

# pair 1: no-iommu default and no-iommu strict (2 VMs at once)
run_boot def 45 "$FLAGS_COMMON kurono.nettest=1 kurono.kldbench.port=$PORT" "$NETQX" '\[nettest\] DONE|KURONO KERNEL PANIC' &
P1=$!
run_boot strict 45 "$FLAGS_COMMON kurono.kld.iommu=strict kurono.nettest=1 kurono.kldbench.port=$PORT" "$NETQX" '\[nettest\] DONE|KURONO KERNEL PANIC' &
P2=$!
wait "$P1" "$P2"
check_main def "default no iommu" def
check_main strict "strict no iommu" strict

# pair 2: intel-iommu q35 and amd-iommu q35 (2 VMs at once)
INTEL_QX="-M q35 -device intel-iommu,caching-mode=on $NETQX"
AMD_QX="-M q35,kernel-irqchip=split -cpu EPYC,vendor=AuthenticAMD -device amd-iommu,intremap=on,xtsup=on $NETQX"
run_boot intel 45 "$FLAGS_COMMON kurono.nettest=1 kurono.kldbench.port=$PORT" "$INTEL_QX" '\[nettest\] DONE|KURONO KERNEL PANIC' &
P1=$!
run_boot amd 30 "$FLAGS_COMMON kurono.nettest=1 kurono.kldbench.port=$PORT" "$AMD_QX" '\[bootanim\] done|KURONO KERNEL PANIC' &
P2=$!
wait "$P1" "$P2"
check_main intel "intel-iommu q35" intel
check_main amd "amd-iommu q35" amd

# pair 3: bar_policy families refused without an IOMMU, desktop still up
I915_FLAGS="$FLAGS_COMMON kurono.kld.take=8086:7d67@fe:0.0 kurono.kld.model=i915:edp"
run_boot i915 20 "$I915_FLAGS" "" '\[bootanim\] done|KURONO KERNEL PANIC' &
P1=$!
run_boot_nv &
P2=$!
wait "$P1" "$P2"
check_main i915 "i915 needs iommu" refusal
check_main nv "nouveau needs iommu" refusal

fail=0
for n in def strict intel amd i915 nv; do
    if [ -f "$WORK/result_$n" ]; then cat "$WORK/result_$n"; else echo "iomp_${n}: FAIL no result"; fail=1; fi
    grep -q ' FAIL' "$WORK/result_$n" 2>/dev/null && fail=1
done
if [ "$fail" = 0 ]; then echo "IOMMU POLICY: PASS"; exit 0; fi
echo "IOMMU POLICY: FAIL"
exit 1
# end
