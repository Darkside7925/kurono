#!/bin/bash
# census_all: measures the upstream driver tree. For every driver in a list (default
# kld/config/census_drivers.txt) this builds the unmodified upstream driver against the shim in
# census-only mode. It records what each one needs from outside itself, and in which state: if it is
# data (the usual case) the function stub corrupts it (must become real) missing - nobody provides it;
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
KLD=$(cd "$HERE/.." && pwd)
ROOT=$(cd "$KLD/.." && pwd)
KVER=$(cat "$KLD/KLD_KERNEL_VERSION")
LIST=${LIST:-$KLD/config/census_drivers.txt}
JOBS=${JOBS:-6}
TMO=${TMO:-300}
BUILDROOT=${BUILDROOT:-census}
KEEP=${KEEP:-0}
REPORT=${REPORT:-1}
RESUME=${RESUME:-0}
MERGE=${MERGE:-0}

# the pinned tree. KLD builds against an already configured and prepared tree. Prefer the
# tree the Makefile would use, then the copy under $HOME/kw/linuxsrc.
if [ -z "${LINUX:-}" ]; then
  for c in "$KLD/../third_party/linux-$KVER" "$HOME/kw/linuxsrc/linux-$KVER"; do
    [ -d "$c/include/linux" ] && { LINUX=$c; break; }
  done
fi
[ -n "${LINUX:-}" ] && [ -d "$LINUX/include/linux" ] || {
  echo "census_all: no configured linux tree; run tools/fetch_linux.sh and set LINUX=" >&2
  exit 2; }
LINUX=$(cd "$LINUX" && pwd)
AUTOCONF=$KLD/build/kgen/include/generated/autoconf.h
[ -f "$AUTOCONF" ] || { echo "census_all: no $AUTOCONF (kgen not built)" >&2; exit 2; }

OUTDIR=$KLD/build
mkdir -p "$OUTDIR" "$OUTDIR/$BUILDROOT"
TSV=$OUTDIR/census.tsv
SYMS=$OUTDIR/census_syms.tsv
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
# per-driver results persist here, NOT in $WORK: a run that is interrupted (or a
# driver that times out) keeps every row it already finished, and RESUME=1 can
# pick up exactly where it stopped. The TSV is assembled from this dir at the end.
ROWDIR=$OUTDIR/$BUILDROOT/.rows
mkdir -p "$ROWDIR"

# subsystem of a driver: the drivers/<top>[/<sub>] path, for the grouped report.
# a driver name is looked up in the resolver's index built once, below.
declare -a NAMES NOTES
if [ "$#" -gt 0 ]; then
  for d in "$@"; do NAMES+=("$d"); NOTES+=(""); done
elif [ -f "$LIST" ]; then
  while IFS= read -r line; do
    line=${line%%$'\r'}
    case "$line" in ''|'#'*) continue ;; esac
    name=${line%%[[:space:]#]*}
    note=""
    case "$line" in *'#'*) note=${line#*#}; note=${note# } ;; esac
    NAMES+=("$name"); NOTES+=("$note")
  done < "$LIST"
else
  echo "census_all: no drivers given and no $LIST" >&2
  exit 2
fi
[ "${#NAMES[@]}" -gt 0 ] || { echo "census_all: empty driver list" >&2; exit 2; }

# the resolver index (one scan for the whole run)
# a JSON snapshot of every module the target subsystems know, so a driver name
# costs no kernel-tree walk per row.
IDX=$WORK/index.tsv
python3 "$KLD/tools/kbuild_resolve.py" --linux "$LINUX" --autoconf "$AUTOCONF" \
    --dirs drivers,sound,net,fs,block,lib --index > "$IDX" 2>"$WORK/idx.err" || {
  echo "census_all: resolver index failed:" >&2; cat "$WORK/idx.err" >&2; exit 2; }

# resolve one driver from the index; prints "subsystem<TAB>enabled<TAB>src1 src2"
resolve() {
  python3 "$KLD/tools/kbuild_resolve.py" --linux "$LINUX" --autoconf "$AUTOCONF" \
      --from-index "$IDX" "$1"
}

# the autoconf a row must be RESOLVED against. The pinned kld.config leaves a
# few drivers off only because their Kconfig deps are x86-absent; the Makefile
# builds those rows from kld/config/censuscfg.config (one shared overlay,
# build/kgen-censuscfg) and config/bluetooth.config. Resolving their source
# list from the base autoconf would drop the objects the overlay enables (b43's
# phy_g/n/lp/ht.c and the tables they link), so every one of those data objects
# then looked like a missing provider (b43_phyops_* were the visible symptom).
# Use the same overlay autoconf the row is compiled with.
overlay_of() {
  # same three rules the Makefile's KGEN_OVERLAY/KGEN_GROUP_OF implement:
  # a per-driver config/<name>.config wins, then the two shared GROUP overlays,
  # then a census name that differs from its family's (snd-sof is the sof
  # family's PCI module and builds from config/sof.config).
  if [ -f "$KLD/config/$1.config" ]; then echo "$1"; return; fi
  case "$1" in
    snd-sof) echo sof ;;
    btusb|btintel|btbcm|btrtl|btmtk|btqca) echo bluetooth ;;
    mvneta|fec|virtio_mem|wacom|snd-mixer-oss|snd-pcm-oss|iwl3945|iwl4965|\
    b43|b43legacy|dwc2|dwc3|mtu3) echo censuscfg ;;
  esac
}
# resolve_row ROW [MODULE]: resolve MODULE (default ROW itself) against the
# config ROW is compiled with. A companion module must be resolved under the
# row's overlay too: drm_display_helper only has its DP objects once the i915
# overlay turns the display helpers on (the base config has no DRM_I915).
#
resolve_row() {
  local d=$1 m=${2:-$1} ac=$AUTOCONF ov
  ov=$(overlay_of "$d")
  if [ -n "$ov" ] && [ -f "$KLD/build/kgen-$ov/include/generated/autoconf.h" ]; then
    # the shared index was built with the BASE autoconf, and --from-index answers
    # from it without re-reading the config. An overlay row must be resolved
    # from its own config, so use a second index built from that overlay's
    # autoconf (built once per overlay, not per row).
    if [ ! -s "$WORK/index-$ov.tsv" ]; then
      python3 "$KLD/tools/kbuild_resolve.py" --linux "$LINUX" \
          --autoconf "$KLD/build/kgen-$ov/include/generated/autoconf.h" \
          --dirs drivers,sound,net,fs,block,lib --index > "$WORK/index-$ov.tsv" \
          2>>"$WORK/idx.err" || return 1
    fi
    python3 "$KLD/tools/kbuild_resolve.py" --linux "$LINUX" \
        --autoconf "$KLD/build/kgen-$ov/include/generated/autoconf.h" \
        --from-index "$WORK/index-$ov.tsv" "$m"
    return
  fi
  python3 "$KLD/tools/kbuild_resolve.py" --linux "$LINUX" --autoconf "$ac" \
      --from-index "$IDX" "$m"
}

# The core library linked into a generic driver. A census must be fair: a driver
# that needs lib/bitmap.c should not show those functions as "stubbed" because
# the family Makefile forgot them. These are unmodified upstream files the drm
# and i2chid families already link (CORELIB_COMMON/STORE/SEQ). Keep it to
# generic, driver-agnostic objects: a wrong guess only moves a symbol between
# the "imported core" and "stubbed" columns, it never breaks the row.
#
# It must mirror CORELIB_COMMON, not an older snapshot of it:
#  - lib/scatterlist.c was dropped from CORELIB_COMMON on purpose (no driver
#    here references sg_*; it was the only source of the iov_iter_extract_pages/
#    vmalloc_to_page/unpin_user_page/is_vmalloc_or_module_addr stubs that then
#    showed up in every one of the 394 rows). Removed here for the same reason.
#  - fs/d_path.c, lib/siphash.c, lib/once.c, net/core/flow_dissector.c and
#    drivers/nvmem/core.c ARE in the families' common set now; leaving them out
#    made fs/seq_file.c's d_path and net/ethernet/eth.c's nvmem/flow-dissect
#    references look like per-driver gaps in every row.
# A driver that really uses scatterlists (crypto, drm, wifi) lists the file in
# its own family core set, where its needs are counted.
# The upstream kernel always builds with -fno-pie; the musl toolchain here
# defaults to PIE (the Makefile says so for the i915/bochs families). In PIE
# code a function address is not a link-time constant, so the kernel's
# alternative_call_2 / clear_page inline asm - which needs an "i" (immediate)
# operand - fails with "impossible constraint in asm". That made ttm and
# gma500_gfx FAIL(compile) for a toolchain reason, not a shim reason. Pin the
# upstream flag for every generic driver. It changes no counted symbol: the
# e1000e and usbcore blocks are byte-identical with and without it.
PIE_FLAGS="-fno-pie"

CORE_COMMON="lib/ctype.c lib/find_bit.c lib/bitmap.c lib/bsearch.c lib/sort.c \
  lib/math/gcd.c lib/kstrtox.c lib/string_helpers.c lib/crc32.c lib/rbtree.c \
  lib/siphash.c lib/once.c net/ethernet/eth.c net/core/flow_dissector.c \
  drivers/nvmem/core.c lib/nlattr.c lib/xarray.c lib/idr.c \
  lib/radix-tree.c lib/kfifo.c lib/kobject.c lib/klist.c kernel/notifier.c \
  drivers/base/devres.c lib/seq_buf.c fs/seq_file.c fs/d_path.c lib/llist.c \
  lib/list_sort.c lib/crc-itu-t.c"

# generated headers the kernel build creates
# Some drivers #include a header that the kernel's own build generates in the
# module's object directory. An out-of-tree census has no kbuild rules, so
# without this step those drivers fail on "No such file" before the shim is
# even reached (xe, radeon, msm rows). Run the SAME generators the kernel
# Makefiles run, into one shared dir, and put it on their include path below.
GEN=$OUTDIR/$BUILDROOT/.gen
gen_headers() {
  local cc=${HOSTCC:-cc}
  mkdir -p "$GEN" || return 0
  # xe: xe_gen_wa_oob <rules> <generated.c> <generated.h> (xe/Makefile).
  if [ ! -s "$GEN/xe/generated/xe_wa_oob.h" ]; then
    mkdir -p "$GEN/xe/generated"
    $cc -O2 -o "$GEN/xe_gen_wa_oob" \
        "$LINUX/drivers/gpu/drm/xe/xe_gen_wa_oob.c" >"$GEN/xe.log" 2>&1 &&
      ( cd "$GEN/xe" && "$GEN/xe_gen_wa_oob" \
          "$LINUX/drivers/gpu/drm/xe/xe_wa_oob.rules" \
          generated/xe_wa_oob.c generated/xe_wa_oob.h ) >>"$GEN/xe.log" 2>&1
  fi
  # radeon: mkregtable <reg_srcs/NAME> > NAME_reg_safe.h (radeon/Makefile).
  if [ ! -s "$GEN/radeon/r100_reg_safe.h" ]; then
    mkdir -p "$GEN/radeon"
    $cc -O2 -o "$GEN/mkregtable" \
        "$LINUX/drivers/gpu/drm/radeon/mkregtable.c" >"$GEN/radeon.log" 2>&1
    for f in "$LINUX"/drivers/gpu/drm/radeon/reg_srcs/*; do
      [ -f "$f" ] || continue
      "$GEN/mkregtable" "$f" > "$GEN/radeon/$(basename "$f")_reg_safe.h" \
        2>>"$GEN/radeon.log"
    done
  fi
  # xe's Kconfig defines DRM_XE_FORCE_PROBE as a string whose default is the
  # empty string. With DRM_XE off in the pinned config the macro is absent and
  # xe_module.c's `= CONFIG_DRM_XE_FORCE_PROBE` initializer is a syntax error.
  # A -D on the command line cannot carry the quotes through make and the
  # shell (the compiler ends up with `-DCONFIG_X=`), so use a forced header.
  if [ ! -s "$GEN/xe/force_probe.h" ]; then
    mkdir -p "$GEN/xe"
    printf '#define CONFIG_DRM_XE_FORCE_PROBE ""\n' > "$GEN/xe/force_probe.h"
  fi
  # msm: registers/gen_header.py --rnn registers --xml X c-defines > X.h
  # (msm/Makefile). Every checked-in XML is generated; sources include the bare
  # header name and the Makefile adds the generated dir to -I.
  if [ -z "$(ls -A "$GEN/msm" 2>/dev/null)" ]; then
    mkdir -p "$GEN/msm"
    for f in "$LINUX"/drivers/gpu/drm/msm/registers/adreno/*.xml \
             "$LINUX"/drivers/gpu/drm/msm/registers/display/*.xml; do
      [ -f "$f" ] || continue
      python3 "$LINUX/drivers/gpu/drm/msm/registers/gen_header.py" \
        --no-validate --rnn "$LINUX/drivers/gpu/drm/msm/registers" \
        --xml "$f" c-defines > "$GEN/msm/$(basename "$f").h" 2>>"$GEN/msm.log"
    done
  fi
}

# extra include dirs and defines for a driver whose Makefile adds them with
# variables the resolver cannot expand (amdgpu's FULL_AMD_PATH, i915's
# subdir-ccflags -DI915), or that point at a generated dir produced above.
gen_include_flags() {
  case "$1" in
    amdgpu) echo "-I$LINUX/drivers/gpu/drm/amd/include/asic_reg \
      -I$LINUX/drivers/gpu/drm/amd/include -I$LINUX/drivers/gpu/drm/amd/amdgpu \
      -I$LINUX/drivers/gpu/drm/amd/pm/inc -I$LINUX/drivers/gpu/drm/amd/pm/swsmu/inc \
      -I$LINUX/drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if \
      -I$LINUX/drivers/gpu/drm/amd/pm/swsmu \
      -I$LINUX/drivers/gpu/drm/amd/pm/swsmu/smu11 \
      -I$LINUX/drivers/gpu/drm/amd/pm/swsmu/smu12 \
      -I$LINUX/drivers/gpu/drm/amd/pm/swsmu/smu13 \
      -I$LINUX/drivers/gpu/drm/amd/pm/swsmu/smu14 \
      -I$LINUX/drivers/gpu/drm/amd/pm/powerplay/inc \
      -I$LINUX/drivers/gpu/drm/amd/pm/powerplay/smumgr \
      -I$LINUX/drivers/gpu/drm/amd/pm/powerplay/hwmgr \
      -I$LINUX/drivers/gpu/drm/amd/pm/legacy-dpm \
      -I$LINUX/drivers/gpu/drm/amd/acp/include \
      -I$LINUX/drivers/gpu/drm/amd/display \
      -I$LINUX/drivers/gpu/drm/amd/display/include \
      -I$LINUX/drivers/gpu/drm/amd/display/modules/inc \
      -I$LINUX/drivers/gpu/drm/amd/display/dc \
      -I$LINUX/drivers/gpu/drm/amd/display/amdgpu_dm \
      -I$LINUX/drivers/gpu/drm/amd/amdkfd" ;;
    radeon) echo "-I$GEN/radeon" ;;
    msm)    echo "-I$GEN/msm -I$LINUX/drivers/gpu/drm/msm/dsi \
      -I$LINUX/drivers/gpu/drm/msm/dp" ;;
    # i915's Makefile has subdir-ccflags-y += -DI915; the headers gate the
    # sprite ioctl prototype (and the module's own symbol names) on it.
    i915)   echo "-DI915" ;;
    # xe's Kconfig defines DRM_XE_FORCE_PROBE as an empty-default string; with
    # DRM_XE off the macro is absent (see gen_headers, which writes the value).
    xe)     echo "-I$GEN/xe -I$LINUX/drivers/gpu/drm/xe/compat-i915-headers \
      -include $GEN/xe/force_probe.h" ;;
  esac
}

# companion modules
# A driver module is not linked with the modules it depends on: the kernel
# loads them side by side and modpost resolves their exports. The census links
# one row at a time, so a symbol exported by a companion module looks like an
# auto stub (or, when its address is read, `stubdata` - the corrupting class)
# even though a real system always has the companion loaded.
#
# Link the companion module's OWN sources for those rows. They are unmodified
# upstream files, so the symbol becomes `core`/`implemented` for the same
# reason any other imported core does. This mirrors what the real families do
# (the iwlwifi/mt7921e families link net/mac80211); it is a census model of
# "driver + the modules it is loaded with", not a change to any driver.
companion_modules() {
  case "$1" in
    # rtlwifi core exports rtl_fw_cb, channel5g/channel5g_80m, rtl_wowlan_fw_cb.
    rtl8188ee|rtl8192ce|rtl8192cu|rtl8192de|rtl8192ee|rtl8723ae|rtl8723be|rtl8821ae)
      echo rtlwifi ;;
    # mt76 core (mac80211.c/dma.c/debugfs.c: mt76_rates, mt76_dma_rx_poll,
    # mt76_queues_read), the x02/792x/connac libraries, and the per-chip common
    # modules that export the ieee80211_ops table.
    mt7603e)      echo "mt76 mt76-connac-lib" ;;
    mt7615e)      echo "mt76 mt7615-common mt76-connac-lib" ;;
    mt76-usb)     echo "mt76 mt76-connac-lib" ;;
    mt76x0e)      echo "mt76 mt76x02-lib mt76x0-common mt76-connac-lib" ;;
    mt76x2e)      echo "mt76 mt76x02-lib mt76x2-common mt76-connac-lib" ;;
    mt7915e)      echo "mt76 mt76-connac-lib" ;;
    mt7996e)      echo "mt76 mt76-connac-lib" ;;
    mt7921-common) echo "mt76 mt792x-lib mt76-connac-lib" ;;
    mt7921e)      echo "mt76 mt792x-lib mt7921-common mt76-connac-lib" ;;
    mt7925e)      echo "mt76 mt792x-lib mt7925-common mt76-connac-lib" ;;
    mt792x-lib)   echo "mt76 mt76-connac-lib" ;;
    # i2c-algo-bit's __i2c_bit_add_bus stores i2c_add_adapter /
    # i2c_add_numbered_adapter in the adapter's algo, and both are i2c-core.
    i2c-algo-bit) echo i2c-core ;;
    # iwlegacy.ko carries common.o (il_isr, il_hdl_csa, il_bg_watchdog, ...);
    # iwl3945.ko/iwl4965.ko only carry the chip files.
    iwl3945|iwl4965) echo iwlegacy ;;
    # iwlmvm/iwldvm are mac80211 drivers of iwlwifi.ko: iwlwifi_mod_params is
    # iwl-drv.c, iwl_dump_desc_assert is fw/dbg.c, both in iwlwifi.ko, and
    # wiphy_delayed_work_timer is cfg80211 (net/wireless/core.c).
    iwlmvm|iwldvm) echo "iwlwifi cfg80211" ;;
    # btusb calls into the protocol modules it is loaded with.
    btusb)        echo "btbcm btintel btmtk" ;;
    # ath10k_pci is a thin PCI front end; the HTC/HTT callbacks live in
    # ath10k_core.ko.
    ath10k_pci)   echo ath10k_core ;;
    # rtw88_pci: mac80211.c (rtw_ops) is in rtw88_core.ko.
    rtw88_pci)    echo rtw88_core ;;
    # 8390.ko is the shared 8390 core; ne2k-pci is the bus front end.
    ne2k-pci)     echo 8390 ;;
    # Intel shared library modules.
    i40e|iavf|ice) echo libie ;;
    ngbe|txgbe)   echo libwx ;;
    # liquidio.ko (main) on top of liquidio-core.ko (lio_core/octeon_device).
    liquidio)     echo liquidio-core ;;
    # fsl-enetc.ko needs fsl-enetc-core.ko and fsl-enetc-mdio.ko. enetc_mdio_lock, the fast-path
    # register lock, lives in enetc_mdio.c. The row is built from config/fsl-enetc.config, where
    # FSL_ENETC selects FSL_ENETC_MDIO as upstream Kconfig does. That keeps the mdio header from
    # emitting the inline stubs that enetc_mdio.c would redefine.
    fsl-enetc)    echo "fsl-enetc-core fsl-enetc-mdio" ;;
    # fsl-dpaa2-eth uses the fsl-mc bus device types (mc-bus-driver.ko).
    fsl-dpaa2-eth) echo mc-bus-driver ;;
    # azx_interrupt is hda_controller.c in snd-hda-codec.ko; the codec
    # helpers the patch modules call are in the same module.
    snd-hda-intel) echo snd-hda-codec ;;
    snd-hda-codec-generic) echo snd-hda-codec ;;
    # patch_realtek is a client of the generic parser: it stores
    # snd_hda_gen_check_power_status (hda_generic.c, snd-hda-codec-generic.ko)
    # in its patch ops, so modprobe loads that module with it.
    snd-hda-codec-realtek) echo "snd-hda-codec snd-hda-codec-generic" ;;
    # the SOF PCI drivers' hda_dsp_*/sof_hda_common_ops are in the hda-common
    # and hda-generic modules.
    # tgl.c also borrows cnl_ipc_dump, which is cnl.c in
    # snd-sof-pci-intel-cnl.ko (MODULE_IMPORT_NS(SND_SOC_SOF_INTEL_CNL)), so
    # that module is loaded beside the tgl one.
    snd-sof-pci-intel-tgl)
      echo "snd-sof-intel-hda-common snd-sof-intel-hda-generic snd-sof-pci-intel-cnl" ;;
    snd-sof-pci-intel-mtl|snd-sof-pci-intel-lnl)
      echo "snd-sof-intel-hda-common snd-sof-intel-hda-generic" ;;
    # dpcm_end_walk_at_be is sound/soc/soc-pcm.c in snd-soc-core.ko.
    snd-sof)      echo snd-soc-core ;;
    # virtio_check_mem_acc_cb is virtio_anchor.c (CONFIG_VIRTIO_ANCHOR), a
    # separate module loaded with virtio.ko.
    virtio)       echo virtio_anchor ;;
    # ehci_cf_port_reset_rwsem is drivers/usb/core/hub.c (usbcore);
    # xhci_msi_irq is xhci-hcd.ko behind the xhci-pci front end, and the front
    # end also calls usb_hcd_irq/usb_add_hcd (usbcore).
    ehci-hcd)     echo usbcore ;;
    xhci-pci)     echo "xhci-hcd usbcore" ;;
    # usb_stor_sense_invalidCDB is in usb-storage.ko.
    uas)          echo usb-storage ;;
    # vmbus_proto_version is drivers/hv/vmbus_drv.c (hv_vmbus).
    hyperv_drm)   echo hv_vmbus ;;
    # i915 stores drm_dp_mst_topology_state_funcs (drm_dp_mst_topology.c) in
    # its mst state; that object is drm_display_helper.ko, which the i915
    # family links too (DRM_DISP_OBJS in kld/Makefile).
    i915)         echo drm_display_helper ;;
    # libdrm helpers: agp_find_bridge is agpgart, ttm_glob is ttm_device.c.
    radeon)       echo agpgart ;;
    amdgpu)       echo ttm ;;
    # uvcvideo's video-node helpers are videobuf2 core; v4l2_type_names is the
    # ioctl core's name table (v4l2-ioctl.c), listed under drv_extra_srcs.
    uvcvideo)     echo "videobuf2-vmalloc videobuf2-common" ;;
    # hid.ko (hid-core/hid-input/hid-quirks/hid-debug/hidraw) is loaded beside
    # every hid transport and device driver; those modules call hid_hw_*,
    # hid_open_report and hid_parse_report in it. The rows below are exactly
    # the ones that reference hid_* without being members of hid.ko themselves
    # (hidraw.c is in hid.ko, so the hidraw row is not here).
    hid-apple|hid-asus|hid-cp2112|hid-elan|hid-generic|hid-google-hammer|\
    hid-ite|hid-lenovo|hid-logitech-dj|hid-logitech-hidpp|hid-microsoft|\
    hid-multitouch|hid-nintendo|hid-playstation|hid-sensor-hub|hid-sony|\
    hid-steam|hid-uclogic|i2c-hid|uhid|usbhid|wacom)
      echo "hid input-core" ;;
    # serio.ko carries serio.c and libps2.c; the PS/2 keyboard/mouse drivers
    # load beside it. i8042 is the third member of serio.ko itself, so it takes
    # only the two (listing serio there would duplicate its own i8042.c).
    atkbd|psmouse) echo "input-core serio libps2" ;;
    i8042)         echo "serio libps2" ;;
    # input-core.ko is loaded beside every input device/handler module:
    # input.c owns input_event(), input_register_device() and the handler
    # dispatch. The rows below are exactly those that reference input_*
    # without a family that already links drivers/input/input.c (i2chid and
    # usbxhci do). Their input use is only reached when a device binds, which
    # is the normal driver contract. The sound rows (snd*) also touch the
    # input API for jack switches but are deliberately left out: input is not
    # their subject, and linking input-core there would grow the row by the
    # core's own dependencies for one or two symbols.
    appletouch|atkbd|atmel_mxt_ts|bcm5974|cyapatp|edt-ft5x06|evdev|\
    ff-memless|goodix_ts|gpio_keys|gpio_keys_polled|hid|hid-apple|hid-asus|\
    hideep|hid-elan|hid-google-hammer|hid-ite|hid-lenovo|\
    hid-logitech-hidpp|hid-microsoft|hid-multitouch|hid-nintendo|hid-playstation|\
    hid-sony|hid-steam|hid-uclogic|iforce|ilitek_ts_i2c|input-leds|joydev|\
    mousedev|novatek-nvt-ts|pcspkr|psmouse|raydium_i2c_ts|sparse-keymap|\
    synaptics_i2c|synaptics_usb|uinput|usbhid|usbkbd|usbmouse|\
    usbtouchscreen|virtio_input|wacom|xpad)
      echo input-core ;;
  esac
}

# Companion sources that are part of a driver's own module but are added to its
# object list through make functions the resolver cannot expand. amdgpu's
# pm/Makefile includes its sub-Makefiles with $(addprefix)/$(addsuffix), so the
# whole swsmu/powerplay half (smu_v*_ip_block, pp_smu_ip_block) is missing from
# its resolved list. The files are part of amdgpu.ko, not a separate module.
drv_extra_srcs() {
  case "$1" in
    # net/mac80211/main.c exports the four ieee80211_emulate_*_chanctx
    # callbacks the mt76/rtw89 drivers store in their ops table. One file is
    # not enough: main.c's own .text references more mac80211 symbols (the
    # scan/ps/tx work callbacks), so link the whole mac80211 module, exactly as
    # the real families do.
    mt7921-common|mt7921e|mt7925e|mt792x-lib|rtw89_core|mt7603e|mt7615e|\
    mt76x0e|mt76x2e|mt7915e|mt7996e|mt76-usb|rtl8188ee|rtl8192ce|rtl8192cu|\
    rtl8192de|rtl8192ee|rtl8723ae|rtl8723be|rtl8821ae)
      echo "$(resolve mac80211 2>/dev/null | cut -f3) $(resolve cfg80211 2>/dev/null | cut -f3)" ;;
    ath10k_pci|ath11k|ath12k|rtw88_pci)
      echo "$(resolve mac80211 2>/dev/null | cut -f3) $(resolve cfg80211 2>/dev/null | cut -f3)" ;;
    # the iwlwifi drivers' families already link mac80211 (CORELIB_iwlwifi is
    # the same core set); nothing extra here.
    # v4l2_type_names is the ioctl core's buffer-type name table and
    # vb2_common_vm_ops is videobuf2-memops.c; both are videodev.ko /
    # videobuf2-memops.ko, not modules of uvcvideo's own.
    uvcvideo) echo "drivers/media/v4l2-core/v4l2-ioctl.c \
      drivers/media/common/videobuf2/videobuf2-memops.c" ;;
    # amdgpu's whole swsmu/powerplay half is included into amdgpu.ko by
    # pm/Makefile with $(addprefix)/$(addsuffix), which the resolver cannot
    # expand, so it is missing from the resolved list. Every file is part of
    # amdgpu.ko itself, not a separate module.
    amdgpu) echo "drivers/gpu/drm/amd/pm/swsmu/amdgpu_smu.c \
      drivers/gpu/drm/amd/pm/swsmu/smu_cmn.c \
      drivers/gpu/drm/amd/pm/swsmu/smu11/smu_v11_0.c \
      drivers/gpu/drm/amd/pm/swsmu/smu12/smu_v12_0.c \
      drivers/gpu/drm/amd/pm/swsmu/smu13/smu_v13_0.c \
      drivers/gpu/drm/amd/pm/swsmu/smu14/smu_v14_0.c \
      drivers/gpu/drm/amd/pm/powerplay/amd_powerplay.c" ;;
  esac
}

# the reused half: shim + imported-core objects
# Every census row compiles the same 40+ lx_emul objects and ~25 upstream core
# objects; only a handful of driver objects differ. They compile to the SAME
# bytes for every generic driver (verified: identical .o hashes), so build them
# ONCE and copy the trees into each driver's build dir. That is most of the
# per-driver cost saved. The two exceptions that change the shim's own flags -
# e1000e's local kobject definitions and the per-family FAMCFLAGS - keep their
# full build (SEED=0 for them).
SEED=$OUTDIR/$BUILDROOT/.seed
seed_ok=0
build_seed() {
  # hidparse is a shim self-test family: no device, but it compiles exactly the
  # shim + core set with the default flags, which is what the seed needs.
  ( cd "$KLD" && timeout 600 make driver=hidparse LINUX="$LINUX" -j"$JOBS" \
      "BUILD=build/$BUILDROOT/.seed" "CORELIB_hidparse=$CORE_COMMON" \
      "FAMCFLAGS_hidparse=$PIE_FLAGS" "SEQ_BOTTOM_FAMILIES=hidparse" census \
  ) > "$WORK/seed.log" 2>&1
  [ -d "$SEED/emul" ] && seed_ok=1
}

# the shim objects are flag-identical per driver except for two families:
# e1000e compiles kobject with its own local copy, the drm families own
# module_ops. those keep a full build.
seed_safe() {
  case "$1" in e1000e|drmcirrus|bochs|i915|i2chid|i2chidsim) return 1 ;; esac
  return 0
}

# build one driver and parse the census. writes "$WORK/<name>.row".
one() {
  local d=$1 note=$2
  local log="$WORK/$d.log" row="$ROWDIR/$d.row"
  local bdir="$OUTDIR/$BUILDROOT/$d"
  # resume: skip a driver whose final row is already on disk from an earlier run.
  if [ "$RESUME" = 1 ] && [ -s "$row" ]; then
    echo "census_all: $d: resumed (row exists)" >&2
    return 0
  fi
  # a fresh attempt owns the row: an interrupted retry must not leave a partial
  # row behind that a later RESUME would trust.
  : > "$row"

  local res sub en srcs incs
  res=$(resolve_row "$d" 2>>"$WORK/resolve.err") || {
    # not resolvable: still a row. This is the "does not even compile" case.
    local why; why=$(grep -m1 "no module '$d'" "$WORK/resolve.err" \
      2>/dev/null | sed 's/.*no module/no module/')
    printf '%s\tnotfound\t-\t0\t0\t0\t0\t0\t0\t%s\n' "$d" "${why:-not in the tree}" >> "$row"
    return 0
  }
  IFS=$'\t' read -r sub en srcs incs <<< "$res"

  # include dirs: the module's own dir (every driver's headers live there) plus
  # every -I its Makefile adds (komeda ../include, i915's many), which is what
  # the real in-tree build has.
  local famflags="$PIE_FLAGS -I$LINUX/$(dirname "${srcs%% *}")" x
  for x in $incs; do famflags="$famflags -I$LINUX/$x"; done
  famflags="$famflags $(gen_include_flags "$d")"

  # the driver's companion modules (see companion_modules) and the in-module
  # sources the resolver cannot reach (see drv_extra_srcs). Their own include
  # dirs are added the same way the driver's are.
  local cm cres esrcs eins ei
  srcs="$srcs $(drv_extra_srcs "$d")"
  for cm in $(companion_modules "$d"); do
    cres=$(resolve_row "$d" "$cm" 2>/dev/null) || continue
    IFS=$'\t' read -r _ _ esrcs eins <<< "$cres"
    srcs="$srcs $esrcs"
    [ -n "$esrcs" ] && famflags="$famflags -I$LINUX/$(dirname "${esrcs%% *}")"
    for ei in $eins; do famflags="$famflags -I$LINUX/$ei"; done
  done
  # ... and each extra source's own directory too (amdgpu's pm files).
  for ei in $(drv_extra_srcs "$d"); do
    famflags="$famflags -I$LINUX/$(dirname "$ei")"
  done

  mkdir -p "$bdir"
  if [ "$seed_ok" = 1 ] && seed_safe "$d"; then
    # the driver objects are compiled fresh; the shim and core halves are the
    # seed's. make still checks the copied objects' timestamps, so they stand.
    cp -a "$SEED/emul" "$bdir/emul" 2>/dev/null || true
    cp -a "$SEED/core" "$bdir/core" 2>/dev/null || true
    cp -a "$SEED/lx_stubs_gen.c" "$bdir/lx_stubs_gen.c" 2>/dev/null || true
    cp -a "$SEED/config.sha256" "$bdir/config.sha256" 2>/dev/null || true
  fi
  # a census driver name that differs from its family/overlay name: snd-sof is
  # the sof family's PCI driver module, and config/sof.config is the overlay a
  # kernel that builds it uses. Without it struct soc_mixer_control has no dobj.
  local kgen_extra=""
  case "$d" in
    snd-sof) kgen_extra="KGEN_GROUP_OF=sof" ;;
  esac
  (
    cd "$KLD" && timeout "$TMO" make driver="$d" LINUX="$LINUX" -j"$JOBS" \
      "BUILD=build/$BUILDROOT/$d" \
      "DRVSRCS_$d=$srcs" "KLD_CENSUS_CORE=$CORE_COMMON" \
      "FAMCFLAGS_$d=$famflags" "SEQ_BOTTOM_FAMILIES=$d" $kgen_extra \
      KLD_DATA_LENIENT=1 census
  ) > "$log" 2>&1
  local rc=$?

  local needed real core stub stubdata miss cov build note2
  note2=$note
  if [ $rc -eq 124 ]; then
    build="timeout"
  elif grep -q 'external symbols needed' "$log"; then
    build="ok"
  elif grep -q 'refusing .* function stub' "$log"; then
    # it compiles, but its symbols are referenced as data with no real provider. That is still
    # a census result, since it names them. It is just not a buildable container.
    build="BLOCKED(data-stub)"
  elif grep -q 'No rule to make target' "$log"; then
    # the module's Kbuild lists an object whose source is not in this tree (or
    # is generated by the real build). That is an input problem, not a shim
    # gap: name the file rather than calling it a generic make failure.
    build="FAIL(source)"
    local missrc
    missrc=$(grep -m1 'No rule to make target' "$log" \
      | sed "s/.*No rule to make target '//; s/'.*//")
    # make names the OBJECT under the build dir; report the SOURCE the tree
    # lacks instead, relative to the kernel tree (that is what to restore).
    case "$missrc" in
      */driver/*) missrc=${missrc#*/driver/} ;;
      */core/*)   missrc=${missrc#*/core/} ;;
    esac
    missrc=${missrc%.o}.c
    note2="missing source: ${missrc:-unknown}"
  else
    local nerr; nerr=$(grep -c ' error:' "$log")
    if [ "$nerr" -gt 0 ]; then
      local first; first=$(grep -m1 ' error:' "$log" | sed 's/^.*\/linux-[0-9.]*\///; s/|/\\|/g' | cut -c1-120)
      printf '%s\t%s\t%s\t%s\t0\t0\t0\t0\t0\t%s\n' \
        "$d" "FAIL(compile:$nerr)" "$sub" "$en" "${first:-compile error}" >> "$row"
      cp "$log" "$OUTDIR/census_$d.log" 2>/dev/null || true
      [ "$KEEP" = 1 ] || rm -rf "$bdir"
      return 0
    fi
    build="FAIL(make)"
  fi

  num() { sed -n "s/^[[:space:]]*$1[^:]*:[[:space:]]*\([0-9]*\).*/\1/p" "$log" | head -1; }
  needed=$(num 'external symbols needed');  needed=${needed:--1}
  real=$(num 'IMPLEMENTED');                real=${real:-0}
  core=$(num 'IMPORTED CORE');              core=${core:-0}
  stub=$(num 'STUBBED (aborts)');           stub=${stub:-0}
  stubdata=$(num 'STUBBED AS DATA');        stubdata=${stubdata:-0}
  miss=$(num 'MISSING');                    miss=${miss:-0}
  # there is no census block in the log (timeout, FAIL or blocked), so nothing was measured.
  if [ "$build" != "ok" ] && [ "$build" != "ok(empty)" ]; then
    needed=0 real=0 core=0 stub=0 stubdata=0 miss=0
  fi
  [ "$needed" -gt 0 ] && cov=$(( (real + core) * 100 / needed )) || cov=0

  # A driver whose pinned-config objects reference nothing outside themselves was compiled
  # but not measured. Either every object was empty (a config-gated .c file) or the module
  # is metadata only. This way the "built" count never credits a row that measured zero
  # symbols.
  if [ "$build" = "ok" ] && [ "$needed" = 0 ]; then
    build="ok(empty)"
  fi

  # per-symbol rows: the state of each symbol, taken from the per-driver txt files that
  # symcensus already wrote into the build dir. They are the exact symbol lists. They are
  # also written to ROWDIR (rebuilt lazily), so RESUME keeps them with the driver row.
  local deliver="$OUTDIR/$BUILDROOT/$d"
  : > "$ROWDIR/$d.syms"
  for st in impl core stubbed stubdata missing; do
    [ -f "$deliver/census_$st.txt" ] || continue
    awk -v d="$d" -v st="$st" '{printf "%s\t%s\t%s\n", d, $1, st}' \
      "$deliver/census_$st.txt" >> "$ROWDIR/$d.syms"
  done

  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$d" "$build" "$sub" "${en:-0}" "$needed" "$((real + core))" "$stub" \
    "$stubdata" "$miss" "$note2" >> "$row"
  cp "$log" "$OUTDIR/census_$d.log" 2>/dev/null || true
  [ "$KEEP" = 1 ] || rm -rf "$bdir"
  echo "census_all: $d: $build needed=$needed real=$((real + core)) stub=$stub miss=$miss" >&2
}

export -f one resolve resolve_row overlay_of
export KLD LINUX AUTOCONF JOBS TMO OUTDIR BUILDROOT KEEP TSV WORK CORE_COMMON RESUME ROWDIR GEN

echo "census_all: ${#NAMES[@]} drivers, JOBS=$JOBS TMO=$TMO LINUX=$LINUX" >&2
# the shim + core half is built once and copied into each row (see build_seed).
build_seed
[ "$seed_ok" = 1 ] && echo "census_all: shim seed built ($SEED)" >&2 ||
  echo "census_all: shim seed failed, every row builds its own shim" >&2
# the kernel-generated headers for the drivers whose module build creates them
gen_headers
echo "census_all: generated headers under $GEN" >&2
# run the drivers one at a time, each with its own -j$JOBS. Two drivers at once
# would be 2*$JOBS compilers, which the shared 20-cpu box cannot hold; -j6 is
# the rule for exactly this reason.
i=0
while [ "$i" -lt "${#NAMES[@]}" ]; do
  one "${NAMES[$i]}" "${NOTES[$i]}"
  i=$((i + 1))
done

# assemble the machine-readable tables from the PERSISTED per-driver rows, so an
# interrupted run still yields a complete table for everything it finished. Only
# the drivers selected in THIS invocation are emitted: a targeted run must not
# resurrect rows another run left in ROWDIR. MERGE=1 keeps the rows of drivers
# this run did not touch, so a targeted re-census updates the world in place.
rows_of() { local d; for d in "${NAMES[@]}"; do cat "$ROWDIR/$d.row" 2>/dev/null; done; true; }
syms_of() { local d; for d in "${NAMES[@]}"; do cat "$ROWDIR/$d.syms" 2>/dev/null; done; true; }
merged_rows() {
  [ "$MERGE" = 1 ] && [ -s "$TSV" ] || { rows_of; return; }
  # keep rows of drivers not named in this run, then this run's fresh rows.
  awk -F'\t' -v list="$(printf '%s\n' "${NAMES[@]}")" \
    'BEGIN{n=split(list,a,"\n"); for(i=1;i<=n;i++) sel[a[i]]=1}
     !/^#/ && !($1 in sel)' "$TSV"
  rows_of
}
merged_syms() {
  [ "$MERGE" = 1 ] && [ -s "$SYMS" ] || { syms_of; return; }
  awk -F'\t' -v list="$(printf '%s\n' "${NAMES[@]}")" \
    'BEGIN{n=split(list,a,"\n"); for(i=1;i<=n;i++) sel[a[i]]=1}
     !/^#/ && !($1 in sel)' "$SYMS"
  syms_of
}
# a targeted run with MERGE=0 replaces the world table. keep the previous
# files first, so a small subset run can never destroy the full census.
prev_rows=0
if [ -s "$TSV" ]; then
  prev_rows=$(awk '!/^#/{n++} END{print n+0}' "$TSV")
fi
if [ "$MERGE" = 0 ] && [ "$prev_rows" -gt "${#NAMES[@]}" ]; then
  cp -f "$TSV" "$TSV.prev"
  [ -f "$SYMS" ] && cp -f "$SYMS" "$SYMS.prev"
fi

{
  printf '# KLD census: one row per driver. %s, kernel %s\n' \
    "$(date '+%Y-%m-%d %H:%M')" "$KVER"
  printf '# driver\tbuild\tsubsystem\tenabled\tneeded\treal\tstubbed\tstubdata\tmissing\tnote\n'
  merged_rows
} > "$TSV.tmp" && mv "$TSV.tmp" "$TSV"
{
  printf '# KLD census: one row per (driver, symbol, state). state: impl core stubbed stubdata missing\n'
  printf '# driver\tsymbol\tstate\tdriver\n'
  merged_syms
} > "$SYMS.tmp" && mv "$SYMS.tmp" "$SYMS"

new_rows=$(awk '!/^#/{n++} END{print n+0}' "$TSV")
if [ "$MERGE" = 0 ] && [ "$prev_rows" -gt "$new_rows" ]; then
  echo "census_all: WARNING: this run wrote $new_rows rows over a $prev_rows-row table;" >&2
  echo "  the previous census.tsv/census_syms.tsv are saved as *.prev." >&2
  echo "  use MERGE=1 for a targeted re-census that keeps the rest of the world." >&2
fi

if [ "$REPORT" = 1 ]; then
  if [ "$MERGE" = 0 ] && [ "$prev_rows" -gt "$new_rows" ] && [ "${FORCE:-0}" != 1 ]; then
    # a partial table would rewrite CENSUS.md as a partial report.
    echo "census_all: CENSUS.md left unchanged (table shrank from $prev_rows to $new_rows rows; FORCE=1 to override)" >&2
  else
    python3 "$KLD/tools/census_report.py" \
      --tsv "$TSV" --syms "$SYMS" --out "$KLD/CENSUS.md" --kernel "$KVER"
  fi
else
  echo "census_all: wrote $TSV and $SYMS" >&2
fi
# end
