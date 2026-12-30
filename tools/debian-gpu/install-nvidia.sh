#!/bin/sh
# install-nvidia.sh installs the NVIDIA driver, NVDEC video decode through VA-API and the Firefox ESR
# prefs in Kurono's Debian 13 (trixie) guest. It is for the RTX 5070 Ti Laptop GPU (GB205, 10de:2f58)
# that `kurono.vm.gpu=nvidia` passes through. Run it in the guest, as root, from a Kurono shell:
set -eu

NV_BRANCH=595
NV_VER=595.112.07
NV_PKG=595.112.07-1
NV_REPO=https://developer.download.nvidia.com/compute/cuda/repos/debian13/x86_64
NV_KEYRING_DEB=cuda-keyring_1.1-1_all.deb
NV_KEYRING_SHA256=d0d4ef986a44400f9db33c600ef33a985175e7cc63d805a10e1839c7a1e78f5f
NV_KEY_FPR=02182E60104FCDC26EAE1B8597A5D4CB8793F200
NV_PIN_PKG="nvidia-driver-pinning-$NV_VER=$NV_PKG"
# open kernel modules (dkms), the userspace driver, nvdec (libnvcuvid1), cuda
# (libcuda1, which nvidia-vaapi-driver loads), gsp firmware, nvidia-smi
NV_PKGS="nvidia-kernel-open-dkms=$NV_PKG nvidia-driver=$NV_PKG nvidia-driver-libs=$NV_PKG nvidia-driver-cuda=$NV_PKG firmware-nvidia-gsp=$NV_PKG libcuda1=$NV_PKG libnvcuvid1=$NV_PKG nvidia-kernel-support=$NV_PKG"
VAAPI_PKG=0.0.18-1~bpo13+1
VAAPI_PKGS="nvidia-vaapi-driver=$VAAPI_PKG vainfo libva2 libavcodec61"
BASE_PKGS="ca-certificates curl gpg pciutils kmod dkms"
LOG=/var/log/kurono-nvidia-install.log
GPU_ID=10de:2f58

if [ "${1:-}" = "--print-packages" ]; then
    echo "base: $BASE_PKGS linux-headers-\$(uname -r)"
    echo "pin: $NV_PIN_PKG"
    echo "nvidia: $NV_PKGS"
    echo "vaapi (trixie-backports): $VAAPI_PKGS"
    exit 0
fi

say() { echo "[kgpu] $*"; echo "[kgpu] $*" >> "$LOG"; }
die() { echo "[kgpu] FAILED: $*" >&2; echo "[kgpu] FAILED: $*" >> "$LOG"; exit 1; }
# apt with its chatter in the log only; the last lines come back on failure
apt_q() {
    if ! DEBIAN_FRONTEND=noninteractive apt-get -y -q -o Dpkg::Options::=--force-confold "$@" >> "$LOG" 2>&1; then
        tail -n 25 "$LOG" >&2
        return 1
    fi
}

mkdir -p "$(dirname "$LOG")"
echo "==== $(date -u '+%Y-%m-%d %H:%M:%S') install-nvidia.sh $NV_VER" >> "$LOG"

# preflight
[ "$(id -u)" = 0 ] || die "run it as root (kguest sh does)"
[ -r /etc/os-release ] || die "no /etc/os-release"
. /etc/os-release
[ "${VERSION_CODENAME:-}" = trixie ] || die "this is for Debian 13 trixie, not ${PRETTY_NAME:-unknown}"
[ "$(dpkg --print-architecture)" = amd64 ] || die "amd64 only"
KREL=$(uname -r)
say "guest kernel $KREL, driver $NV_VER (branch $NV_BRANCH)"
if [ ! -d "/lib/modules/$KREL" ]; then
    die "/lib/modules/$KREL is missing: the kernel Kurono boots (DEBKERN.BIN) has no modules in this disk image; install the matching linux-image package first"
fi
case "$KREL" in
    *-cloud-amd64) say "warning: $KREL is the cloud kernel; the standard linux-image-amd64 kernel is the tested one" ;;
esac
getent hosts developer.download.nvidia.com >/dev/null 2>&1 || die "no DNS for developer.download.nvidia.com (is the guest online?)"

# base tools and the headers dkms builds against
say "apt-get update"
apt_q update || die "apt-get update"
say "installing $BASE_PKGS linux-headers-$KREL"
apt_q install --no-install-recommends $BASE_PKGS "linux-headers-$KREL" ||
    die "could not install linux-headers-$KREL (an older kernel's headers may only be on snapshot.debian.org; upgrade the guest kernel and DEBKERN.BIN together)"
# nvidia-drm needs drm in the running kernel; the cloud flavour may lack it
if ! modinfo -k "$KREL" drm >/dev/null 2>&1 && [ ! -d /sys/module/drm ]; then
    die "kernel $KREL has no drm module, so nvidia-drm cannot load. boot the standard Debian kernel (linux-image-amd64) as DEBKERN.BIN"
fi

GPU_SEEN=0
if lspci -n -d "$GPU_ID" 2>/dev/null | grep -q .; then
    GPU_SEEN=1
    say "gpu: $(lspci -nn -d "$GPU_ID" | head -n 1)"
elif lspci -n -d 10de: 2>/dev/null | grep -q .; then
    GPU_SEEN=1
    say "warning: an NVIDIA device that is not $GPU_ID: $(lspci -nn -d 10de: | head -n 1)"
else
    say "no NVIDIA GPU in this guest (boot Kurono with kurono.vm.gpu=nvidia, then kguest start debian); installing anyway, the module load is skipped"
fi

# NVIDIA's repository: the keyring package checked by sha256, the key by fingerprint
if [ ! -s /usr/share/keyrings/cuda-archive-keyring.gpg ] || ! dpkg -s cuda-keyring >/dev/null 2>&1; then
    T=$(mktemp -d)
    say "fetching $NV_KEYRING_DEB"
    curl -fsSL --retry 3 -o "$T/$NV_KEYRING_DEB" "$NV_REPO/$NV_KEYRING_DEB" || die "download of $NV_KEYRING_DEB"
    echo "$NV_KEYRING_SHA256  $T/$NV_KEYRING_DEB" | sha256sum -c - >> "$LOG" 2>&1 || die "$NV_KEYRING_DEB sha256 mismatch"
    dpkg -i "$T/$NV_KEYRING_DEB" >> "$LOG" 2>&1 || die "dpkg -i $NV_KEYRING_DEB"
    rm -rf "$T"
fi
FPR=$(gpg --show-keys --with-colons /usr/share/keyrings/cuda-archive-keyring.gpg 2>/dev/null | awk -F: '$1 == "fpr" { print $10; exit }')
[ "$FPR" = "$NV_KEY_FPR" ] || die "NVIDIA repository key fingerprint is '$FPR', expected $NV_KEY_FPR"
say "NVIDIA repository key $FPR ok"

# the driver, pinned to one release
apt_q update || die "apt-get update (NVIDIA repository)"
say "pinning the driver to $NV_VER"
apt_q install "$NV_PIN_PKG" || die "install $NV_PIN_PKG"
say "installing the open kernel modules + driver $NV_VER (downloads ~500 MB, dkms builds for $KREL)"
apt_q install --no-install-recommends $NV_PKGS || die "driver install (see $LOG)"

if ! modinfo -k "$KREL" nvidia >/dev/null 2>&1; then
    dkms status >> "$LOG" 2>&1 || true
    for f in /var/lib/dkms/nvidia*/*/build/make.log; do [ -f "$f" ] && tail -n 30 "$f" >&2; done
    die "the nvidia module was not built for $KREL (dkms status and make.log are in $LOG)"
fi
say "nvidia module built: $(modinfo -k "$KREL" -F version nvidia) ($(modinfo -k "$KREL" -F license nvidia))"

# module options for this guest
# the guest has no msi (Kurono hides it; INTx is forwarded), no acpi (no
# runtime d3 for the dgpu), and no display on the card: kms on for VA-API,
# no fbdev console
cat > /etc/modprobe.d/kurono-nvidia.conf <<'EOF'
# kurono debian guest with a passed-through nvidia gpu (install-nvidia.sh)
blacklist nouveau
options nouveau modeset=0
options nvidia NVreg_EnableMSI=0 NVreg_DynamicPowerManagement=0x00
options nvidia-drm modeset=1 fbdev=0
softdep nvidia post: nvidia-drm
EOF
say "wrote /etc/modprobe.d/kurono-nvidia.conf"

LOADED=0
if [ "$GPU_SEEN" = 1 ] && [ "${KGPU_NO_LOAD:-0}" != 1 ]; then
    if grep -qs '^nouveau ' /proc/modules; then
        say "nouveau is loaded: reboot the guest (kguest stop; kguest start debian) and run this again"
    else
        say "loading nvidia + nvidia-drm"
        if modprobe nvidia >> "$LOG" 2>&1 && modprobe nvidia-drm >> "$LOG" 2>&1; then
            LOADED=1
        fi
        dmesg 2>/dev/null | grep -E 'NVRM|nvidia' | tail -n 25 >> "$LOG" || true
        if [ "$LOADED" = 1 ] && nvidia-smi -L >> "$LOG" 2>&1; then
            say "nvidia-smi: $(nvidia-smi -L | head -n 1)"
        else
            LOADED=0
            say "the driver did not come up; the NVRM lines:"
            dmesg 2>/dev/null | grep -E 'NVRM' | tail -n 15 || true
        fi
    fi
elif [ "$GPU_SEEN" = 1 ]; then
    say "KGPU_NO_LOAD=1: not loading the modules"
fi

# NVDEC through VA-API, and Firefox ESR
if [ "${KGPU_NO_VAAPI:-0}" != 1 ]; then
    if ! grep -rqs '^[^#]*trixie-backports' /etc/apt/sources.list /etc/apt/sources.list.d/; then
        echo 'deb http://deb.debian.org/debian trixie-backports main' > /etc/apt/sources.list.d/kurono-trixie-backports.list
        say "added trixie-backports (main)"
        apt_q update || die "apt-get update (backports)"
    fi
    # the exact version picks it from backports; its dependencies stay on trixie
    say "installing nvidia-vaapi-driver $VAAPI_PKG + vainfo + libavcodec61"
    apt_q install --no-install-recommends $VAAPI_PKGS || die "nvidia-vaapi-driver install"
    grep -qs '^LIBVA_MESSAGING_LEVEL' /etc/libva.conf || echo 'LIBVA_MESSAGING_LEVEL=1' >> /etc/libva.conf

    # nvidia-vaapi-driver README, Firefox 137+ (trixie has 140 ESR)
    for d in /usr/lib/firefox-esr/defaults/pref /usr/lib/firefox/defaults/pref; do
        case "$d" in /usr/lib/firefox/*) [ -d /usr/lib/firefox ] || continue ;; esac
        mkdir -p "$d"
        cat > "$d/kurono-nvidia-vaapi.js" <<'EOF'
// kurono: nvdec video decode through nvidia-vaapi-driver on the passed-through gpu (install-nvidia.sh)
pref("media.ffmpeg.vaapi.enabled", true);
pref("media.hardware-video-decoding.force-enabled", true);
pref("media.rdd-ffmpeg.enabled", true);
pref("widget.dmabuf.force-enabled", true);
pref("gfx.x11-egl.force-enabled", true);
EOF
    done
    cat > /usr/local/bin/firefox-nvidia <<'EOF'
#!/bin/sh
# firefox esr with nvdec through va-api on the passed-through nvidia gpu (install-nvidia.sh)
export LIBVA_DRIVER_NAME=nvidia
export NVD_BACKEND="${NVD_BACKEND:-direct}"
export MOZ_DISABLE_RDD_SANDBOX=1
exec firefox-esr "$@"
EOF
    chmod 755 /usr/local/bin/firefox-nvidia
    printf 'export LIBVA_DRIVER_NAME=nvidia\nexport NVD_BACKEND=direct\n' > /etc/profile.d/kurono-nvidia-vaapi.sh
    say "Firefox prefs in /usr/lib/firefox-esr/defaults/pref/kurono-nvidia-vaapi.js, launcher /usr/local/bin/firefox-nvidia"
    command -v firefox-esr >/dev/null 2>&1 || say "note: firefox-esr is not installed yet; the prefs and the launcher wait for it"

    if [ "$LOADED" = 1 ]; then
        R=$(ls /dev/dri/renderD* 2>/dev/null | head -n 1)
        if [ -n "$R" ] && LIBVA_DRIVER_NAME=nvidia NVD_BACKEND=direct vainfo --display drm --device "$R" >> "$LOG" 2>&1; then
            say "vainfo on $R: $(LIBVA_DRIVER_NAME=nvidia vainfo --display drm --device "$R" 2>/dev/null | grep -c VAProfile) profiles (H264/HEVC/AV1 decode expected)"
        elif [ -n "$R" ] && LIBVA_DRIVER_NAME=nvidia NVD_BACKEND=egl vainfo --display drm --device "$R" >> "$LOG" 2>&1; then
            say "vainfo works with NVD_BACKEND=egl only: set NVD_BACKEND=egl in /usr/local/bin/firefox-nvidia"
        else
            say "vainfo failed (no render node or the driver refused): see $LOG"
        fi
    fi
fi

say "DONE: driver $NV_VER$( [ "$LOADED" = 1 ] && echo ', loaded' || echo ', not loaded' ). start Firefox with: vm run firefox-nvidia <url>"
exit 0
# end
