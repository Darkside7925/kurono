# KLD out-of-tree build harness.
#
#   make driver=e1000e          build the container for one driver
#   make driver=e1000e census   build + print the symbol census
#   make clean
#
# Produces a musl-static Kurono userspace binary with the unmodified upstream driver
# sources and lx_emul. The Kurono kernel links none of this, and it has to stay that way.
#
# The kernel version is pinned in KLD_KERNEL_VERSION and must not drift. See
# feats/kld-linux-driver-compat/readme.md.

driver    ?= e1000e
# a family may pin its own tree (KLD_KERNEL_VERSION.<family>); only nouveau
# does, see nouveau.mk.
KVER      := $(shell cat KLD_KERNEL_VERSION.$(driver) 2>/dev/null || cat KLD_KERNEL_VERSION)
LINUX     ?= ../third_party/linux-$(KVER)
BUILD     := build/$(driver)

# generated headers are snapshotted per worktree. The shared linux tree is configured under a lock,
# and no compile may read its generated dirs: another worker's config would change our layouts. a
# family with its own overlay (kld/config/<family>.config, for example i915) gets build/kgen-<family>,
# built from kld.config plus that overlay. Other families are not touched by it.
KGEN_GROUP_OF := $(if $(filter btusb btintel btbcm btrtl btmtk btqca,$(driver)),bluetooth,$(if $(filter mvneta fec virtio_mem wacom snd-mixer-oss snd-pcm-oss iwl3945 iwl4965 b43 b43legacy dwc2 dwc3 mtu3,$(driver)),censuscfg,))
# group overlay first, then the driver's own: gen_config keeps the last line
# per symbol, so a per-driver config (btqca on top of bluetooth) refines its
# group.
KGEN_OVERLAY := $(strip $(if $(KGEN_GROUP_OF),config/$(KGEN_GROUP_OF).config,) \
                 $(wildcard config/$(driver).config))
ifneq ($(KGEN_OVERLAY),)
KGEN_NAME := $(if $(filter config/$(driver).config,$(KGEN_OVERLAY)),$(driver),$(KGEN_GROUP_OF))
KGEN := $(abspath build/kgen-$(KGEN_NAME))
KGEN_ENV := KLD_KGEN="$(KGEN)" KLD_CONFIG_OVERLAY="$(abspath $(KGEN_OVERLAY))" KLD_FAMILY="$(KGEN_NAME)" KLD_DRIVER="$(driver)"
else
KGEN := $(abspath build/kgen)
KGEN_ENV :=
endif
KGEN_SRC := kld/config/kld.config
KGEN_GEN := $(shell $(KGEN_ENV) LINUX="$(LINUX)" bash tools/gen_config.sh)
$(info $(KGEN_GEN))
KGEN_CHECK := $(shell $(KGEN_ENV) bash tools/kgen_check.sh 2>&1)
ifneq ($(KGEN_CHECK),)
$(error $(KGEN_CHECK))
endif
KGEN_STALE := $(shell $(KGEN_ENV) bash tools/kgen_stale.sh 2>&1)
$(info $(KGEN_STALE))
# the SCSI families need the generated scsi_devinfo_tbl.c that scsi_sysfs.c
# #includes (drivers/scsi/Makefile's sed rule). write it into this family's
# build dir before anything compiles; -I$(BUILD)/scsi_gen is in FAMCFLAGS.
#
SCSI_GEN := $(shell if [ -n "$(filter $(driver),usb_storage ahci)" ]; then \
  bash tools/gen_scsi_devinfo.sh "$(abspath $(BUILD))/scsi_gen" "$(abspath $(LINUX))" 2>&1; fi)
MUSLCC    ?= musl-gcc

# where each supported driver's sources live inside the vendored tree.
DRVDIR_e1000e := $(LINUX)/drivers/net/ethernet/intel/e1000e
# H2 census candidates (single-module directories; not built into a container,
# `make driver=X census` only counts what they need). see tools/census_matrix.sh.
DRVDIR_igb    := $(LINUX)/drivers/net/ethernet/intel/igb
DRVDIR_igc    := $(LINUX)/drivers/net/ethernet/intel/igc
DRVDIR_e1000  := $(LINUX)/drivers/net/ethernet/intel/e1000
DRVDIR        := $(DRVDIR_$(driver))

# explicit source lists (paths inside the vendored tree) for families and
# tests, instead of a directory wildcard.
DRVSRCS_r8169 := drivers/net/ethernet/realtek/r8169_main.c drivers/net/ethernet/realtek/r8169_firmware.c drivers/net/ethernet/realtek/r8169_phy_config.c \
                 drivers/net/phy/realtek.c
# igc (Intel I225/I226). explicit list from drivers/net/ethernet/intel/igc/
# Makefile with IGC_LEDS off in the pinned config.
DRVSRCS_igc := drivers/net/ethernet/intel/igc/igc_main.c \
  drivers/net/ethernet/intel/igc/igc_mac.c \
  drivers/net/ethernet/intel/igc/igc_i225.c \
  drivers/net/ethernet/intel/igc/igc_base.c \
  drivers/net/ethernet/intel/igc/igc_nvm.c \
  drivers/net/ethernet/intel/igc/igc_phy.c \
  drivers/net/ethernet/intel/igc/igc_diag.c \
  drivers/net/ethernet/intel/igc/igc_ethtool.c \
  drivers/net/ethernet/intel/igc/igc_ptp.c \
  drivers/net/ethernet/intel/igc/igc_dump.c \
  drivers/net/ethernet/intel/igc/igc_tsn.c \
  drivers/net/ethernet/intel/igc/igc_xdp.c
TEST_igc := tests/igc_init.c
# device buffers wherever the card reaches, qemu's 82574l is the test card for it
FAMCFLAGS_e1000e := -DKLD_DMA_WIDE
FAMCFLAGS_igc := -DKLD_MMIO_SIM -DKLD_MMIO_SIM_IOMAP
# tg3 (broadcom tigon3 pci ethernet). one source file; its probe needs the
# mmio model seam and the generic mii helpers.
DRVSRCS_tg3 := drivers/net/ethernet/broadcom/tg3.c
TEST_tg3 := tests/tg3_init.c
FAMCFLAGS_tg3 := -DKLD_MMIO_SIM -DKLD_MMIO_SIM_IOMAP
CORELIB_tg3 = $(CORELIB_r8169) drivers/net/mii.c
# atlantic (aquantia/marvell aqtion 1g/2.5g/5g/10g pci ethernet). the whole
# directory except optional macsec/ptp drivers; the model seam answers its
# register and firmware mailbox accesses.
DRVSRCS_atlantic := drivers/net/ethernet/aquantia/atlantic/aq_main.c \
  drivers/net/ethernet/aquantia/atlantic/aq_nic.c \
  drivers/net/ethernet/aquantia/atlantic/aq_pci_func.c \
  drivers/net/ethernet/aquantia/atlantic/aq_vec.c \
  drivers/net/ethernet/aquantia/atlantic/aq_ring.c \
  drivers/net/ethernet/aquantia/atlantic/aq_hw_utils.c \
  drivers/net/ethernet/aquantia/atlantic/aq_ethtool.c \
  drivers/net/ethernet/aquantia/atlantic/aq_drvinfo.c \
  drivers/net/ethernet/aquantia/atlantic/aq_filters.c \
  drivers/net/ethernet/aquantia/atlantic/aq_phy.c \
  drivers/net/ethernet/aquantia/atlantic/aq_ptp.c \
  drivers/net/ethernet/aquantia/atlantic/hw_atl/hw_atl_a0.c \
  drivers/net/ethernet/aquantia/atlantic/hw_atl/hw_atl_b0.c \
  drivers/net/ethernet/aquantia/atlantic/hw_atl/hw_atl_utils.c \
  drivers/net/ethernet/aquantia/atlantic/hw_atl/hw_atl_utils_fw2x.c \
  drivers/net/ethernet/aquantia/atlantic/hw_atl/hw_atl_llh.c \
  drivers/net/ethernet/aquantia/atlantic/hw_atl2/hw_atl2.c \
  drivers/net/ethernet/aquantia/atlantic/hw_atl2/hw_atl2_utils.c \
  drivers/net/ethernet/aquantia/atlantic/hw_atl2/hw_atl2_utils_fw.c \
  drivers/net/ethernet/aquantia/atlantic/hw_atl2/hw_atl2_llh.c \
  drivers/net/ethernet/aquantia/atlantic/macsec/macsec_api.c
TEST_atlantic := tests/atlantic_init.c
FAMCFLAGS_atlantic := -DKLD_MMIO_SIM -DKLD_MMIO_SIM_IOMAP -I$(LINUX)/drivers/net/ethernet/aquantia/atlantic
CORELIB_atlantic = $(CORELIB_e1000e) drivers/net/mii.c
# alx (qualcomm atheros ar816x/ar817x pci ethernet). three source files; the
# register model answers its pci config (pm cap), mdio phy, rings and irq.
#
DRVSRCS_alx := drivers/net/ethernet/atheros/alx/main.c \
  drivers/net/ethernet/atheros/alx/ethtool.c \
  drivers/net/ethernet/atheros/alx/hw.c
TEST_alx := tests/alx_init.c
FAMCFLAGS_alx := -DKLD_MMIO_SIM -DKLD_MMIO_SIM_IOMAP -I$(LINUX)/drivers/net/ethernet/atheros/alx
CORELIB_alx = $(CORELIB_e1000e) drivers/net/mii.c
# the realtek phy driver must register before r8169 probes. built in so its
# module_init is an initcall run by lx_corelib_init.
BUILTIN_r8169 := drivers/net/phy/realtek.c
TEST_r8169 := tests/r8169_init.c
FAMCFLAGS_r8169 := -DKLD_MMIO_SIM -DKLD_MMIO_SIM_IOMAP
# rtl8139 (QEMU -device rtl8139). QEMU's model reports revision 0x20, i.e. an
# enhanced 8139C+ chip, so the matching upstream driver is 8139cp.c (8139too
# refuses rev 0x20 with "use 8139cp"). one file; its directory holds many
# unrelated drivers, so it needs an explicit source list, not a DRVDIR wildcard.
#
DRVSRCS_rtl8139 := drivers/net/ethernet/realtek/8139cp.c
# pcnet32 (QEMU -device pcnet, PCI 1022:2000, the AMD 79c970 PCnet-PCI II).
# one source file in a directory that holds many unrelated AMD drivers, so it
# needs an explicit source list. it drives the generic mii helpers
# (drivers/net/mii.c) the intel families already link.
DRVSRCS_pcnet32 := drivers/net/ethernet/amd/pcnet32.c
# ne2k-pci (QEMU -device ne2k_pci, PCI 10ec:8029, the RTL8029 clone). kbuild
# links ne2k-pci.o with the shared 8390.o core (which #includes lib8390.c).
#
DRVSRCS_ne2k_pci := drivers/net/ethernet/8390/ne2k-pci.c \
                    drivers/net/ethernet/8390/8390.c
# both objects carry a module_init (8390's is a no-op that only makes it a
# module), so MULTI renames each alias and the harness runs them in kernel
# order.
MULTI_ne2k_pci := 1
TEST_ne2k_pci := tests/ne2k_pci_init.c
# vmxnet3 (QEMU -device vmxnet3, PCI 15ad:07b0). three objects make the one
# upstream module; only vmxnet3_drv.c holds module_init.
DRVSRCS_vmxnet3 := drivers/net/vmxnet3/vmxnet3_drv.c \
                   drivers/net/vmxnet3/vmxnet3_ethtool.c \
                   drivers/net/vmxnet3/vmxnet3_xdp.c
# virtio-net (QEMU -device virtio-net-pci). the virtio bus (virtio.c,
# virtio_ring.c), the modern PCI transport (virtio_pci + virtio_pci_modern_dev),
# and the net driver itself. the object lists come from drivers/virtio/Makefile
# and drivers/net/Makefile with CONFIG_VIRTIO_PCI/_RING/MODERN_DEV/NET=y.
DRVSRCS_virtio_net := drivers/virtio/virtio.c drivers/virtio/virtio_ring.c \
  drivers/virtio/virtio_anchor.c drivers/virtio/virtio_pci_modern_dev.c \
  drivers/virtio/virtio_pci_modern.c drivers/virtio/virtio_pci_common.c \
  drivers/net/virtio_net.c
# three module entries in one container: the virtio bus (core_initcall, which
# collapses to module_init under -DMODULE), the virtio-pci driver and the net
# driver. each needs its own alias name; the harness runs them in that order.
MULTI_virtio_net := 1
TEST_virtio_net := tests/virtio_net_init.c
# virtio_ring's non-DMA path hands virt_to_phys(vring) to the device; in a
# container that must be the broker's bus address, not the VA (see
# lx_emul/shim-include/asm/io.h). only this family opts in.
FAMCFLAGS_virtio_net := -DKLD_PHYS_BUS
# the block core's own source list, shared by every family that sits on it
# (blocktest, virtio_blk). all obj-y upstream, so BUILTIN. defined here, before
# DRVSRCS_virtio_blk, because that is an immediate (:=) expansion.
BLOCKCORE_SRCS := block/bio.c block/blk-core.c block/blk-mq.c \
                  block/blk-mq-tag.c block/blk-mq-sched.c block/elevator.c \
                  block/blk-settings.c block/blk-merge.c block/blk-flush.c \
                  block/blk-stat.c block/blk-timeout.c block/blk-lib.c \
                  block/blk-mq-cpumap.c block/genhd.c block/disk-events.c \
                  block/blk-mq-sysfs.c block/blk-sysfs.c block/blk-ia-ranges.c \
                  block/blk-mq-virtio.c
# the SCSI core underneath usb-storage / sd_mod: upstream's scsi_mod (the mid
# layer, minus netlink) + scsi_common (the command tables) + sd_mod (the disk
# class driver). scsi_mod is obj-y upstream, so BUILTIN: its subsys_initcall
# (init_scsi) runs through lx_corelib_init, creating shost_class, the request
# module and the sense caches before any driver probes. sd_mod is a normal
# module. scsi_sysfs.c #includes a GENERATED scsi_devinfo_tbl.c (the BLIST_*
# flag names); tools/gen_scsi_devinfo.sh writes it into build/ and the family
# adds that dir to the include path - the same sed rule drivers/scsi/Makefile
# uses, not a source patch.
SCSICORE_SRCS := drivers/scsi/scsi.c drivers/scsi/hosts.c \
                 drivers/scsi/scsi_ioctl.c drivers/scsi/scsicam.c \
                 drivers/scsi/scsi_error.c drivers/scsi/scsi_lib.c \
                 drivers/scsi/constants.c drivers/scsi/scsi_lib_dma.c \
                 drivers/scsi/scsi_scan.c drivers/scsi/scsi_sysfs.c \
                 drivers/scsi/scsi_devinfo.c drivers/scsi/scsi_sysctl.c \
                 drivers/scsi/scsi_proc.c drivers/scsi/scsi_debugfs.c \
                 drivers/scsi/scsi_trace.c drivers/scsi/scsi_logging.c \
                 drivers/scsi/scsi_pm.c \
                 drivers/scsi/scsi_common.c drivers/scsi/sd.c
# virtio-blk (QEMU -device virtio-blk-pci, modern+IOMMU like virtio-net). the
# same virtio transport as virtio-net plus the block driver, and - the point of
# this family - the real block core underneath it (BLOCKCORE_SRCS, the same
# list blocktest links). three module entries run in initcall order: the virtio
# bus, virtio-pci, then virtio_blk, whose module_init registers a blkdev major
# and a virtio driver. the block core is obj-y, so BUILTIN (no -DMODULE): its
# initcalls (init_bio, genhd_device_init) run through lx_corelib_init.
DRVSRCS_virtio_blk := drivers/virtio/virtio.c drivers/virtio/virtio_ring.c \
  drivers/virtio/virtio_anchor.c drivers/virtio/virtio_pci_modern_dev.c \
  drivers/virtio/virtio_pci_modern.c drivers/virtio/virtio_pci_common.c \
  drivers/block/virtio_blk.c $(BLOCKCORE_SRCS)
BUILTIN_virtio_blk := $(BLOCKCORE_SRCS)
MULTI_virtio_blk := 1
# the block core reads four DATA symbols no object defines (empty_zero_page,
# laptop_mode, vm_event_states, force_irqthreads_key); blocktest_data.c is their
# real container storage, shared with the block test exactly as the block core
# itself is.
TEST_virtio_blk := tests/virtio_blk_init.c tests/blocktest_data.c
FAMCFLAGS_virtio_blk := -DKLD_PHYS_BUS -I$(LINUX)/block \
                       -include $(CURDIR)/lx_emul/kimpl/lx_undef_block.h
# usb/xhci (QEMU -device qemu-xhci). the usb core (drivers/usb/core/Makefile's
# usbcore-y list with CONFIG_USB_PCI/ACPI on, minus the usbfs halves that need a
# mounted fs), usb-common, and the xhci hcd (drivers/usb/host/Makefile's
# xhci-hcd-y list with DBGCAP/DEBUG_FS/tracing off). two module entries in one
# container: usb_init() (subsys_initcall -> module_init) must run before
# xhci_pci_init(), whose pci probe calls usb_add_hcd()/usb_register_root_hub().
#
DRVSRCS_usbxhci := drivers/usb/common/common.c \
  drivers/usb/core/usb.c drivers/usb/core/hub.c drivers/usb/core/hcd.c \
  drivers/usb/core/urb.c drivers/usb/core/message.c drivers/usb/core/driver.c \
  drivers/usb/core/config.c drivers/usb/core/file.c drivers/usb/core/buffer.c \
  drivers/usb/core/sysfs.c drivers/usb/core/endpoint.c drivers/usb/core/devio.c \
  drivers/usb/core/notify.c \
  drivers/usb/core/generic.c drivers/usb/core/quirks.c drivers/usb/core/devices.c \
  drivers/usb/core/phy.c drivers/usb/core/port.c drivers/usb/core/hcd-pci.c \
  drivers/usb/host/xhci.c drivers/usb/host/xhci-mem.c \
  drivers/usb/host/xhci-ext-caps.c drivers/usb/host/xhci-ring.c \
  drivers/usb/host/xhci-hub.c drivers/usb/host/xhci-dbg.c \
  drivers/usb/host/xhci-pci.c \
  drivers/hid/usbhid/hid-core.c drivers/hid/usbhid/hiddev.c \
  drivers/hid/usbhid/hid-pidff.c \
  drivers/hid/hid-core.c drivers/hid/hid-input.c drivers/hid/hid-quirks.c \
  drivers/hid/hid-debug.c drivers/hid/hid-generic.c drivers/hid/hidraw.c drivers/hid/hid-debug.c \
  drivers/input/input.c drivers/input/input-mt.c drivers/input/input-compat.c \
  drivers/input/input-poller.c drivers/input/ff-core.c drivers/input/touchscreen.c
MULTI_usbxhci := 1
TEST_usbxhci := tests/usbxhci_init.c
# usb mass storage (QEMU -device usb-storage behind -device qemu-xhci): the
# usbxhci set (usbcore + the xhci hcd) PLUS the USB mass-storage transport
# (drivers/usb/storage), the SCSI mid layer + sd_mod (SCSICORE_SRCS) and the
# real block core (BLOCKCORE_SRCS). usb-storage is a usb_INTERFACE driver, so
# the container must own the xhci controller: the hub driver enumerates the
# emulated disk on it, usb-storage's probe registers a SCSI host and sd_mod
# attaches and calls device_add_disk. init order (module entries): usb_init,
# init_scsi (the SCSI core; BUILTIN, actually already run by lx_corelib_init),
# usb-storage, sd, then xhci-pci whose probe enumerates. no HID in this family.
#
DRVSRCS_usb_storage := drivers/usb/common/common.c \
  drivers/usb/core/usb.c drivers/usb/core/hub.c drivers/usb/core/hcd.c \
  drivers/usb/core/urb.c drivers/usb/core/message.c drivers/usb/core/driver.c \
  drivers/usb/core/config.c drivers/usb/core/file.c drivers/usb/core/buffer.c \
  drivers/usb/core/sysfs.c drivers/usb/core/endpoint.c drivers/usb/core/devio.c \
  drivers/usb/core/notify.c \
  drivers/usb/core/generic.c drivers/usb/core/quirks.c drivers/usb/core/devices.c \
  drivers/usb/core/phy.c drivers/usb/core/port.c drivers/usb/core/hcd-pci.c \
  drivers/usb/host/xhci.c drivers/usb/host/xhci-mem.c \
  drivers/usb/host/xhci-ext-caps.c drivers/usb/host/xhci-ring.c \
  drivers/usb/host/xhci-hub.c drivers/usb/host/xhci-dbg.c \
  drivers/usb/host/xhci-pci.c \
  drivers/usb/storage/scsiglue.c drivers/usb/storage/protocol.c \
  drivers/usb/storage/transport.c drivers/usb/storage/usb.c \
  drivers/usb/storage/initializers.c drivers/usb/storage/sierra_ms.c \
  drivers/usb/storage/option_ms.c drivers/usb/storage/usual-tables.c \
  $(SCSICORE_SRCS) $(BLOCKCORE_SRCS)
# the SCSI mid layer calls transport_setup/add/configure_device (scsi_scan,
# scsi_sysfs) unconditionally; they live in drivers/base/attribute_container.c
# + transport_class.c, both obj-y upstream. a usb-storage host registers no
# transport class, so the real code is just a walk over an EMPTY container list
# - importing it is cheaper and truer than stubbing them off (a stub aborted the
# container the moment the first scsi device was scanned). no initcalls, so
# normal (module) compilation is fine.
DRVSRCS_usb_storage += drivers/base/attribute_container.c \
                        drivers/base/transport_class.c
# every SCSI probe (scsi_execute_cmd: INQUIRY, capacity, sense) maps the
# command buffer onto a request through blk_rq_map_kern, which lives in
# block/blk-map.c (obj-y upstream). sd's read path uses the bio path, so this
# is the passthrough mapping only - no iov_iter user copy is reached.
DRVSRCS_usb_storage += block/blk-map.c block/blk-pm.c
# scsi_mod and the block core are obj-y upstream: no -DMODULE (their initcalls
# run through lx_corelib_init, and genhd's subsys_initcall refuses -DMODULE).
BUILTIN_usb_storage := drivers/scsi/scsi.c drivers/scsi/hosts.c \
  drivers/scsi/scsi_ioctl.c drivers/scsi/scsicam.c drivers/scsi/scsi_error.c \
  drivers/scsi/scsi_lib.c drivers/scsi/constants.c drivers/scsi/scsi_lib_dma.c \
  drivers/scsi/scsi_scan.c drivers/scsi/scsi_sysfs.c drivers/scsi/scsi_devinfo.c \
  drivers/scsi/scsi_sysctl.c drivers/scsi/scsi_proc.c drivers/scsi/scsi_debugfs.c \
  drivers/scsi/scsi_trace.c drivers/scsi/scsi_logging.c drivers/scsi/scsi_pm.c \
  drivers/scsi/scsi_common.c $(BLOCKCORE_SRCS)
MULTI_usb_storage := 1
TEST_usb_storage := tests/usb_storage_init.c tests/blocktest_data.c
# the generated scsi_devinfo_tbl.c lives in build/scsi_gen (tools/
# gen_scsi_devinfo.sh); -I$(BUILD)/scsi_gen lets scsi_sysfs.c #include it by
# its bare name. the block cgroup view and the block header dir are the same
# the other block families use. -fno-pie: sd.c's clear_page() expands the
# kernel's alternative_call_2 asm, which needs an absolute address operand the
# musl toolchain's default PIE cannot give (the same reason i915/bochs pin it).
#
FAMCFLAGS_usb_storage := -DKLD_PHYS_BUS -fno-pie -I$(LINUX)/block \
                       -I$(BUILD)/scsi_gen \
                       -include $(CURDIR)/lx_emul/kimpl/lx_undef_block.h
# usb-audio (QEMU -device usb-audio behind -device qemu-xhci): the usb core +
# the xhci hcd the usbxhci family already proves, plus the unmodified
# snd-usb-audio class driver (sound/usb) and snd-usbmidi-lib, on the ALSA core
# the sndhda family links. no HID/input: the audio interface is a usb_driver.
# object lists are kbuild2mk.py output against this family's own snapshot
# (config/sndusb.config -> build/kgen-sndusb), so they cannot drift from the
# in-tree build.
SNDUSB_ACPI := $(KGEN)/include/generated/autoconf.h
SNDUSB_OBJS := $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/usb/Makefile snd-usb-audio $(SNDUSB_ACPI)) \
               $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/usb/Makefile snd-usbmidi-lib $(SNDUSB_ACPI))
DRVSRCS_sndusb := drivers/usb/common/common.c \
  drivers/usb/core/usb.c drivers/usb/core/hub.c drivers/usb/core/hcd.c \
  drivers/usb/core/urb.c drivers/usb/core/message.c drivers/usb/core/driver.c \
  drivers/usb/core/config.c drivers/usb/core/file.c drivers/usb/core/buffer.c \
  drivers/usb/core/sysfs.c drivers/usb/core/endpoint.c drivers/usb/core/devio.c \
  drivers/usb/core/notify.c \
  drivers/usb/core/generic.c drivers/usb/core/quirks.c drivers/usb/core/devices.c \
  drivers/usb/core/phy.c drivers/usb/core/port.c drivers/usb/core/hcd-pci.c \
  drivers/usb/host/xhci.c drivers/usb/host/xhci-mem.c \
  drivers/usb/host/xhci-ext-caps.c drivers/usb/host/xhci-ring.c \
  drivers/usb/host/xhci-hub.c drivers/usb/host/xhci-dbg.c \
  drivers/usb/host/xhci-pci.c \
  $(addprefix sound/usb/,$(patsubst %.o,%.c,$(SNDUSB_OBJS)))
MULTI_sndusb := 1
TEST_sndusb := tests/sndusb_init.c
# bare-name includes: sound/usb's own headers are quoted; the ALSA core's are
# <sound/...> through -I$(LINUX)/include. the trace header of sound/core is
# pulled by pcm_lib under -I$(LINUX)/sound/core (as sndhda does).
FAMCFLAGS_sndusb := -I$(LINUX)/sound/core -I$(LINUX)/sound/usb
# cameras: the usb core without an hcd (lx_usbdev.c is a virtual one), upstream
# v4l2 core, videobuf2, uvcvideo and vivid.
DRVSRCS_uvc := drivers/usb/common/common.c \
  $(addprefix drivers/usb/core/,usb.c hub.c hcd.c urb.c message.c driver.c config.c file.c buffer.c sysfs.c endpoint.c devio.c notify.c generic.c quirks.c devices.c phy.c port.c) \
  $(addprefix drivers/media/v4l2-core/,v4l2-dev.c v4l2-ioctl.c v4l2-device.c v4l2-fh.c v4l2-event.c v4l2-subdev.c v4l2-common.c v4l2-ctrls-core.c v4l2-ctrls-api.c v4l2-ctrls-request.c v4l2-ctrls-defs.c v4l2-dv-timings.c v4l2-mc.c) \
  $(addprefix drivers/media/mc/,mc-device.c mc-devnode.c mc-entity.c mc-request.c) \
  $(addprefix drivers/media/common/videobuf2/,videobuf2-core.c videobuf2-v4l2.c videobuf2-memops.c videobuf2-vmalloc.c videobuf2-dma-contig.c frame_vector.c) \
  drivers/media/common/v4l2-tpg/v4l2-tpg-core.c drivers/media/common/v4l2-tpg/v4l2-tpg-colors.c drivers/media/common/uvc.c \
  $(addprefix drivers/media/usb/uvc/,uvc_driver.c uvc_queue.c uvc_v4l2.c uvc_video.c uvc_ctrl.c uvc_status.c uvc_isight.c uvc_debugfs.c uvc_metadata.c uvc_entity.c) \
  $(addprefix drivers/media/test-drivers/vivid/,vivid-core.c vivid-ctrls.c vivid-vid-common.c vivid-vbi-gen.c vivid-vid-cap.c vivid-vid-out.c vivid-kthread-cap.c vivid-kthread-out.c vivid-radio-rx.c vivid-radio-tx.c vivid-radio-common.c vivid-rds-gen.c vivid-sdr-cap.c vivid-vbi-cap.c vivid-vbi-out.c vivid-osd.c vivid-meta-cap.c vivid-meta-out.c vivid-kthread-touch.c vivid-touch-cap.c) \
  lib/fonts/fonts.c lib/fonts/font_8x16.c
MULTI_uvc := 1
TEST_uvc := tests/uvc_init.c
CORELIB_uvc = $(CORELIB_usbxhci) lib/idr.c lib/xarray.c lib/radix-tree.c
LDWRAP_uvc := -Wl,--wrap=cdev_add -Wl,--wrap=cdev_del -Wl,--wrap=vfree
# usb-serial (QEMU -device usb-serial, an FTDI FT232-style device, behind
# -device qemu-xhci): the usbxhci usb core + xhci hcd PLUS the usb serial core
# (drivers/usb/serial) and ftdi_sio, on the TTY core. ftdi_sio is a usb_interface
# driver, so the container must own the xhci controller: usb_serial_probe
# enumerates the FTDI interface, allocates its port and registers ttyUSB0 with
# the TTY core (tty_init must already have run via lx_corelib_init, it is a
# device_initcall). init order: usb_init, usbserial, ftdi_sio, xhci-pci.
# no HID/input in this family.
# the TTY core objects drivers/tty/Makefile lists for CONFIG_TTY (no VT, no pty,
# no sysrq, no extra ldiscs - see config/usbserial.config). n_tty is the line
# discipline usb-serial's ports run.
TTYCORE_SRCS := drivers/tty/tty_io.c drivers/tty/n_tty.c \
                drivers/tty/tty_ioctl.c drivers/tty/tty_ldisc.c \
                drivers/tty/tty_buffer.c drivers/tty/tty_port.c \
                drivers/tty/tty_mutex.c drivers/tty/tty_ldsem.c \
                drivers/tty/tty_baudrate.c drivers/tty/tty_jobctrl.c \
                drivers/tty/n_null.c
DRVSRCS_usbserial := drivers/usb/common/common.c \
  drivers/usb/core/usb.c drivers/usb/core/hub.c drivers/usb/core/hcd.c \
  drivers/usb/core/urb.c drivers/usb/core/message.c drivers/usb/core/driver.c \
  drivers/usb/core/config.c drivers/usb/core/file.c drivers/usb/core/buffer.c \
  drivers/usb/core/sysfs.c drivers/usb/core/endpoint.c drivers/usb/core/devio.c \
  drivers/usb/core/notify.c \
  drivers/usb/core/generic.c drivers/usb/core/quirks.c drivers/usb/core/devices.c \
  drivers/usb/core/phy.c drivers/usb/core/port.c drivers/usb/core/hcd-pci.c \
  drivers/usb/host/xhci.c drivers/usb/host/xhci-mem.c \
  drivers/usb/host/xhci-ext-caps.c drivers/usb/host/xhci-ring.c \
  drivers/usb/host/xhci-hub.c drivers/usb/host/xhci-dbg.c \
  drivers/usb/host/xhci-pci.c \
  drivers/usb/serial/usb-serial.c drivers/usb/serial/generic.c \
  drivers/usb/serial/bus.c drivers/usb/serial/ftdi_sio.c
MULTI_usbserial := 1
TEST_usbserial := tests/usbserial_init.c
# bluetooth over USB (Intel BE200-class on a laptop; no QEMU model). the same
# usbcore the usbxhci family proved (drivers/usb/core), the USB HCI transport
# (drivers/bluetooth/btusb.c) and the four protocol libraries it calls by name
# (btintel/btbcm/btrtl/btmtk), all compiled with the bluetooth config overlay
# (config/bluetooth.config) that turns BT on for them alone. no xhci and no HID:
# btusb binds a usb interface, so a host load only needs usb_init() (the bus and
# the generic/hub drivers) before btusb's usb_driver registers. two module
# entries; the harness runs usb_init() then btusb.
DRVSRCS_btusb := drivers/usb/common/common.c \
  drivers/usb/core/usb.c drivers/usb/core/hub.c drivers/usb/core/hcd.c \
  drivers/usb/core/urb.c drivers/usb/core/message.c drivers/usb/core/driver.c \
  drivers/usb/core/config.c drivers/usb/core/file.c drivers/usb/core/buffer.c \
  drivers/usb/core/sysfs.c drivers/usb/core/endpoint.c drivers/usb/core/devio.c \
  drivers/usb/core/notify.c \
  drivers/usb/core/generic.c drivers/usb/core/quirks.c drivers/usb/core/devices.c \
  drivers/usb/core/phy.c drivers/usb/core/port.c \
  drivers/bluetooth/btusb.c drivers/bluetooth/btintel.c \
  drivers/bluetooth/btbcm.c drivers/bluetooth/btrtl.c drivers/bluetooth/btmtk.c \
  $(addprefix net/bluetooth/,af_bluetooth.c hci_core.c hci_conn.c hci_event.c hci_sync.c \
    hci_sysfs.c hci_codec.c hci_sock.c eir.c mgmt.c mgmt_util.c mgmt_config.c lib.c \
    l2cap_core.c l2cap_sock.c smp.c sco.c ecdh_helper.c coredump.c \
    hidp/core.c hidp/sock.c) \
  drivers/hid/hid-core.c drivers/hid/hid-input.c drivers/hid/hid-quirks.c drivers/hid/hid-generic.c drivers/hid/hidraw.c drivers/hid/hid-debug.c \
  drivers/input/input.c drivers/input/input-mt.c drivers/input/ff-core.c drivers/input/input-poller.c
MULTI_btusb := 1
TEST_btusb := tests/btusb_init.c
# usb-net (QEMU -device usb-net behind -device qemu-xhci). QEMU 10's usb-net is
# an RNDIS device (0525:a4a2, "QEMU USB RNDIS Net"), so the Linux path is
# usbnet + cdc_ether + rndis_host over the usbcore + xhci host stack the
# usbxhci family already proved. the three usb-net objects are one upstream
# module each (usbnet is the shared core, cdc_ether and rndis_host register the
# two usb_drivers); MULTI renames their module_init aliases and the harness runs
# usb_init, cdc_ether, rndis_host, then the xhci probe in kernel order.
#
DRVSRCS_usbnet := drivers/usb/common/common.c \
  drivers/usb/core/usb.c drivers/usb/core/hub.c drivers/usb/core/hcd.c \
  drivers/usb/core/urb.c drivers/usb/core/message.c drivers/usb/core/driver.c \
  drivers/usb/core/config.c drivers/usb/core/file.c drivers/usb/core/buffer.c \
  drivers/usb/core/sysfs.c drivers/usb/core/endpoint.c drivers/usb/core/devio.c \
  drivers/usb/core/notify.c \
  drivers/usb/core/generic.c drivers/usb/core/quirks.c drivers/usb/core/devices.c \
  drivers/usb/core/phy.c drivers/usb/core/port.c drivers/usb/core/hcd-pci.c \
  drivers/usb/host/xhci.c drivers/usb/host/xhci-mem.c \
  drivers/usb/host/xhci-ext-caps.c drivers/usb/host/xhci-ring.c \
  drivers/usb/host/xhci-hub.c drivers/usb/host/xhci-dbg.c \
  drivers/usb/host/xhci-pci.c \
  drivers/net/usb/usbnet.c drivers/net/usb/cdc_ether.c \
  drivers/net/usb/rndis_host.c drivers/net/usb/r8152.c \
  drivers/net/usb/ax88179_178a.c drivers/net/usb/cdc_ncm.c
MULTI_usbnet := 1
TEST_usbnet := tests/usbnet_init.c
# usbnet.h includes its own rndis_host.h/cdc.h by bare name through the
# <linux/usb/...> path only, but -I the driver dir matches upstream's Kbuild.
FAMCFLAGS_usbnet := -I$(LINUX)/drivers/net/usb
# ahci (QEMU -device ich9-ahci, PCI 8086:2922). the whole Linux SATA core:
# libata (core/scsi/eh/transport/trace/sata/sff/bmdma/pmp; bmdma lives in
# libata-sff.c in this kernel) + libahci + the ahci
# pci driver, on the SCSI mid layer + sd_mod + the real block core the
# usb_storage family already links. libata's ata_init() is a subsys_initcall
# (BUILTIN below: it creates the transport classes and the SCSI transport
# template before any device arrives); sd and the ahci pci driver are modules
# the harness runs in kernel order, then the ahci probe registers the host and
# libata schedules the port probes on the async workqueue. CONFIG_ATA_ACPI is
# undefined for this family (lx_undef_ata.h): a container has no ACPI namespace.
#
ATA_CORE_SRCS := drivers/ata/libata-core.c drivers/ata/libata-scsi.c \
                 drivers/ata/libata-eh.c drivers/ata/libata-transport.c \
                 drivers/ata/libata-trace.c drivers/ata/libata-sata.c \
                 drivers/ata/libata-sff.c drivers/ata/libata-pmp.c
DRVSRCS_ahci := $(ATA_CORE_SRCS) drivers/ata/libahci.c drivers/ata/ahci.c \
  $(SCSICORE_SRCS) $(BLOCKCORE_SRCS) \
  drivers/base/attribute_container.c drivers/base/transport_class.c \
  block/blk-map.c block/blk-pm.c
BUILTIN_ahci := $(ATA_CORE_SRCS) \
  drivers/scsi/scsi.c drivers/scsi/hosts.c \
  drivers/scsi/scsi_ioctl.c drivers/scsi/scsicam.c drivers/scsi/scsi_error.c \
  drivers/scsi/scsi_lib.c drivers/scsi/constants.c drivers/scsi/scsi_lib_dma.c \
  drivers/scsi/scsi_scan.c drivers/scsi/scsi_sysfs.c drivers/scsi/scsi_devinfo.c \
  drivers/scsi/scsi_sysctl.c drivers/scsi/scsi_proc.c drivers/scsi/scsi_debugfs.c \
  drivers/scsi/scsi_trace.c drivers/scsi/scsi_logging.c drivers/scsi/scsi_pm.c \
  drivers/scsi/scsi_common.c $(BLOCKCORE_SRCS)
MULTI_ahci := 1
TEST_ahci := tests/ahci_init.c tests/blocktest_data.c
# the block family view (blk-cgroup off, the block header dir) plus libata's
# own header dir and the ACPI-off force include. -fno-pie: sd.c/link code uses
# clear_page's alternative asm, as in usb_storage.
FAMCFLAGS_ahci := -DKLD_PHYS_BUS -fno-pie -I$(LINUX)/block -I$(LINUX)/drivers/ata \
                 -I$(BUILD)/scsi_gen \
                 -include $(CURDIR)/lx_emul/kimpl/lx_undef_block.h \
                 -include $(CURDIR)/lx_emul/kimpl/lx_undef_ata.h
DRVSRCS_hidparse := drivers/hid/hid-core.c drivers/hid/hid-quirks.c drivers/hid/hid-debug.c
TEST_hidparse    := tests/hidparse.c
# intel hd-audio (QEMU -device intel-hda, the ich6 controller 8086:2668):
# the unmodified snd-hda-intel pci driver, the snd-hda-codec common objects and
# the generic + realtek + hdmi codec drivers, on top of the unmodified ALSA core
# (sound/core + sound/hda). every upstream module init is renamed by
# MULTI_sndhda and tests/sndhda_init.c runs them in kernel order before the pci
# probe. patch_realtek is the driver that binds a real laptop's ALC codec; the
# file is listed explicitly because CONFIG_SND_HDA_CODEC_REALTEK selects
# SND_HDA_GENERIC_LEDS, whose LEDS_CLASS/NEW_LEDS selects the base kld.config
# keeps out, and the driver source does not depend on the symbol. its
# companion-amp and LED paths are declined in lx_sndbase.c (-ENODEV: no
# I2C/SPI amp bus, no LED class in the container).
DRVSRCS_sndhda := sound/pci/hda/hda_intel.c \
                  sound/pci/hda/hda_codec.c sound/pci/hda/hda_bind.c \
                  sound/pci/hda/hda_jack.c sound/pci/hda/hda_auto_parser.c \
                  sound/pci/hda/hda_sysfs.c sound/pci/hda/hda_controller.c \
                  sound/pci/hda/hda_generic.c \
                  sound/pci/hda/patch_hdmi.c sound/pci/hda/hda_eld.c \
                  sound/pci/hda/patch_realtek.c
MULTI_sndhda := 1
TEST_sndhda  := tests/sndhda_init.c
# upstream's own ccflags: hda_intel/hda_controller include their trace headers
# by bare name, pcm_lib/pcm_native include sound/core's.
FAMCFLAGS_sndhda := -I$(LINUX)/sound/pci/hda -I$(LINUX)/sound/core -I$(LINUX)/sound/hda

# intel sound open firmware (SOF) is the DSP path on modern laptops, Arrow Lake included. This is the
# ASoC stack, not the legacy HDA controller that the sndhda family covers: the ASoC core (sound/soc),
# the SOF core with IPC3 and IPC4 and the topology (sound/soc/sof), the Intel PCI glue and its
# per-generation ops, and the Intel ACPI machine tables.
SOF_ACPI := $(KGEN)/include/generated/autoconf.h
# sound/soc (ASoC core). soc-ac97.o is not this family's path (no AC'97 codec)
# and kbuild2mk lists it unconditionally (it does not evaluate the Makefile's
# ifneq); drop it here like the other families trim their lists.
SOF_SOC_CORE_OBJS := $(filter-out soc-ac97.o,$(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/Makefile snd-soc-core $(SOF_ACPI)))
SOF_SOC_ACPI_OBJS := $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/Makefile snd-soc-acpi $(SOF_ACPI))
SOF_CORE_OBJS := $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/sof/Makefile snd-sof $(SOF_ACPI))
SOF_DEV_OBJS  := $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/sof/Makefile snd-sof-pci $(SOF_ACPI)) \
                 $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/sof/Makefile snd-sof-acpi $(SOF_ACPI)) \
                 $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/sof/Makefile snd-sof-utils $(SOF_ACPI))
# The per-generation PCI drivers all define the same MODULE_DEVICE_TABLE symbol
# (__mod_pci__sof_pci_ids_device_table, from the file-local sof_pci_ids[]). A real kernel never sees
# the clash, because each is its own .ko, but one container links them all. Keep pci-mtl.c, the one
# that binds Arrow Lake: its rc table holds HDA_MTL, HDA_ARL and HDA_ARL_S.
SOF_INTEL_OBJS := $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/sof/intel/Makefile snd-sof-intel-hda-common $(SOF_ACPI)) \
                  $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/sof/intel/Makefile snd-sof-intel-hda-generic $(SOF_ACPI)) \
                  $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/sof/intel/Makefile snd-sof-intel-hda $(SOF_ACPI)) \
                  $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/sof/intel/Makefile snd-sof-intel-hda-mlink $(SOF_ACPI)) \
                  $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/sof/intel/Makefile snd-sof-pci-intel-mtl $(SOF_ACPI))
# the Intel machine tables (snd_soc_acpi_intel_{mtl,arl,lnl,ptl}_machines and
# the shared SOC/SDW ones) pci-mtl.c and its siblings reference.
SOF_MATCH_OBJS := $(shell python3 -I tools/kbuild2mk.py $(LINUX)/sound/soc/intel/common/Makefile snd-soc-acpi-intel-match $(SOF_ACPI))
DRVSRCS_sof := $(addprefix sound/soc/,$(patsubst %.o,%.c,$(SOF_SOC_CORE_OBJS) $(SOF_SOC_ACPI_OBJS))) \
               $(addprefix sound/soc/sof/,$(patsubst %.o,%.c,$(SOF_CORE_OBJS) $(SOF_DEV_OBJS))) \
               $(addprefix sound/soc/sof/intel/,$(patsubst %.o,%.c,$(SOF_INTEL_OBJS))) \
               $(addprefix sound/soc/intel/common/,$(patsubst %.o,%.c,$(SOF_MATCH_OBJS)))
# several modules in one container: each object's module_init alias gets its
# own name, the harness calls the ones that matter.
MULTI_sof := 1
TEST_sof  := tests/sof_init.c
# bare-name includes: sof-priv.h/hda.h/sof-pci-dev.h from sound/soc/sof, the
# intel/ headers from sound/soc/sof/intel, hdac_hda.h from sound/soc/codecs, and
# the ACPICA-style sound/soc headers.
# sound/hda + sound/core are needed by the trace objects (sound/hda/trace.c has
# TRACE_INCLUDE_PATH "." so its own dir must be on the include path, exactly as
# FAMCFLAGS_sndhda does) and by the codec headers.
FAMCFLAGS_sof := -I$(LINUX)/sound/soc/sof -I$(LINUX)/sound/soc/sof/intel \
                 -I$(LINUX)/sound/soc/sof/xtensa -I$(LINUX)/sound/soc \
                 -I$(LINUX)/sound/soc/intel/common -I$(LINUX)/sound/soc/codecs \
                 -I$(LINUX)/sound/hda -I$(LINUX)/sound/core -I$(LINUX)/include/sound
# (CORELIB_sof is defined further down, next to CORELIB_sndhda: it reuses
# CORELIB_COMMON/STORE and REGMAP_SRCS, which are only assigned there, so an
# early := would expand them to nothing.)
# the HID parser test links the common shim, whose device/kobject code expects
# the real lib/kobject.c+klist+notifier (KLD_KOBJECT_LOCAL is e1000e-only).
CORELIB_hidparse = $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE)
# shim self-test family: no device, runs kld_test_main() instead of a driver.
# the three upstream lib self-tests are compiled as driver objects so their
# module_init aliases are renamed by MULTI_apitest and callable by name.
TEST_apitest     := tests/apitest.c tests/apitest_crypto.c tests/apitest_wpa.c tests/apitest_irq.c tests/apitest_net.c tests/apitest_pci.c tests/apitest_lib.c tests/apitest_link.c
# host-run test of the imported regmap core: no device and no broker, so the
# static container ELF is run directly on linux (like --kld-ids).
TEST_regmaptest  := tests/regmaptest.c
# recursive: CORELIB_COMMON/STORE are defined further down the file.
CORELIB_regmaptest = $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE) $(REGMAP_SRCS) $(REGMAP_LIBS)
# host-run test of the imported skb core (the kmalloc paths; the page-frag
# half is covered by the e1000e QEMU regression).
TEST_skbtest     := tests/skbtest.c
CORELIB_skbtest  = $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE)
# host-run test of the imported timer wheel (timer.c + the lx_timerup.c tick
# thread). no device, no broker: the static ELF runs on Linux.
TEST_timertest   := tests/timertest.c
CORELIB_timertest = $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE)
# host-run test of the imported workqueue core (its kworkers, delayed work and
# cancellation). no device, no broker.
TEST_wqtest      := tests/wqtest.c
CORELIB_wqtest   = $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE)
# host-run test of the imported hrtimer core (low-res queues driven by the
# periodic tick thread). no device, no broker.
TEST_hrtimertest := tests/hrtimertest.c
CORELIB_hrtimertest = $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE)
# host-run tests of the hand-written lx_emul shims (printk, si_meminfo, ktime,
# hand timer/workqueue, kthread park/stop, genl post_doit, checked park).
TEST_shimtest    := tests/shimtest.c
CORELIB_shimtest = $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE)
# host-run test of the drm shim (ww_mutex wait/die, shmem folio references).
TEST_kdrmtest    := tests/kdrmtest.c
CORELIB_kdrmtest = $(CORELIB_drmcirrus)
# host-run test of the imported fs/seq_file.c core (the real seq_open/read/
# single_open/seq_printf paths and the lx_seqbase iov_iter copy). no device and
# no broker.
TEST_seqtest     := tests/seqtest.c
CORELIB_seqtest  = $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE) $(SEQ_CORE_SRCS)
# host-run test of the imported block core (the block layer's first half).
# the block layer is a subsystem, not one source list: this family links the
# real blk-mq request path and proves it against an in-memory null_blk-style
# queue with a software queue_rq. all objects are obj-y upstream, so they are
# compiled BUILT-IN (no -DMODULE): their initcalls land in .initcallN and
# lx_corelib_init runs every level, exactly as the drm dma-buf half does. see
# the BLOCK section below for the split between this test family and the
# drivers that will reuse the same object list.
TEST_blocktest   := tests/blocktest.c tests/blocktest_data.c
DRVSRCS_blocktest := $(BLOCKCORE_SRCS)
BUILTIN_blocktest := $(DRVSRCS_blocktest)
# the block core's device-model edges: the kobject/klist/notifier store the
# gendisk class and the bdev holder code walk, devres (register_blkdev and the
# queue's managed resources), and the kstrtox/nlattr the sysfs attributes parse
# through. these are the same unmodified cores the usb/wifi families link.
CORELIB_blocktest := lib/xarray.c lib/radix-tree.c lib/idr.c lib/rbtree.c \
                     lib/percpu-refcount.c lib/percpu_counter.c \
                     lib/sbitmap.c lib/llist.c lib/once.c \
                     lib/find_bit.c lib/bitmap.c lib/bsearch.c \
                     lib/kobject.c lib/klist.c kernel/notifier.c \
                     drivers/base/devres.c lib/nlattr.c lib/kstrtox.c \
                     lib/ctype.c lib/kfifo.c lib/string_helpers.c \
                     lib/math/gcd.c lib/sort.c lib/seq_buf.c \
                     lib/scatterlist.c mm/mempool.c lib/crc32.c lib/group_cpus.c
FAMCFLAGS_blocktest := -I$(LINUX)/block \
                       -include $(CURDIR)/lx_emul/kimpl/lx_undef_block.h
# host-run test of the imported firmware loader core: the fw_path search, the
# ".." rejection, a successful read, -ENOENT and the nowait worker. no device,
# no broker; the file lives where the container resolves /lib/firmware. the
# loader core itself is appended below via FW_LOADER_FAMILIES.
TEST_fwtest      := tests/fwtest.c
CORELIB_fwtest   = $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE)
TEST_iwlwifi     := tests/iwlwifi_init.c tests/wifi_ctl.c
# HID-over-I2C simulation: upstream i2c-hid + hid + hid-multitouch + input core
# against a software ELAN06FA model. no PCI, no ACPI, no pinctrl.
DRVSRCS_hidsim := drivers/i2c/i2c-boardinfo.c drivers/i2c/i2c-core-base.c \
  drivers/i2c/i2c-core-smbus.c drivers/i2c/i2c-core-acpi.c \
  drivers/hid/i2c-hid/i2c-hid-core.c drivers/hid/i2c-hid/i2c-hid-dmi-quirks.c \
  drivers/hid/hid-core.c drivers/hid/hid-input.c drivers/hid/hid-quirks.c \
  drivers/hid/hidraw.c drivers/hid/hid-debug.c \
  drivers/hid/hid-generic.c drivers/hid/hid-multitouch.c \
  drivers/gpio/gpiolib.c drivers/gpio/gpiolib-devres.c drivers/gpio/gpiolib-acpi-core.c drivers/gpio/gpiolib-acpi-quirks.c drivers/gpio/gpio-mockup.c \
  drivers/input/input.c drivers/input/input-mt.c drivers/input/input-compat.c \
  drivers/input/input-poller.c drivers/input/ff-core.c drivers/input/touchscreen.c
TEST_hidsim      := tests/hidsim.c tests/elan06fa_model.c tests/hidsim_acpi_data.c
MULTI_hidsim     := 1
BUILTIN_hidsim   := drivers/gpio/gpiolib.c drivers/gpio/gpiolib-acpi-core.c drivers/gpio/gpiolib-acpi-quirks.c
FAMCFLAGS_hidsim := -I$(LINUX)/drivers/hid/i2c-hid
DRVSRCS_apitest  := lib/test_xarray.c lib/test_ida.c lib/test_rhashtable.c
MULTI_apitest    := 1
# the laptop touchpad stack (ELAN06FA, i2c-hid over LPSS i2c 80:15.1, GpioInt on
# INTC1084), bottom to top. needs the fragment-configured headers:
#   make driver=i2chid LINUX=../third_party/linux-6.12.99-kld
TEST_i2chid     := tests/i2chid_init.c
TEST_tplogic    := tests/tp_logic_test.c
DRVSRCS_i2chid := drivers/mfd/intel-lpss.c drivers/mfd/intel-lpss-pci.c drivers/mfd/mfd-core.c \
  drivers/i2c/busses/i2c-designware-common.c drivers/i2c/busses/i2c-designware-master.c \
  drivers/i2c/busses/i2c-designware-platdrv.c \
  drivers/acpi/resource.c drivers/acpi/utils.c drivers/acpi/property.c \
  drivers/i2c/i2c-boardinfo.c drivers/i2c/i2c-core-base.c drivers/i2c/i2c-core-smbus.c drivers/i2c/i2c-core-acpi.c \
  drivers/pinctrl/intel/pinctrl-intel.c drivers/pinctrl/intel/pinctrl-meteorpoint.c \
  drivers/pinctrl/core.c drivers/pinctrl/pinctrl-utils.c drivers/pinctrl/pinmux.c \
  drivers/pinctrl/pinconf.c drivers/pinctrl/pinconf-generic.c \
  drivers/gpio/gpiolib.c drivers/gpio/gpiolib-devres.c drivers/gpio/gpiolib-acpi-core.c drivers/gpio/gpiolib-acpi-quirks.c \
  drivers/hid/i2c-hid/i2c-hid-core.c drivers/hid/i2c-hid/i2c-hid-dmi-quirks.c drivers/hid/i2c-hid/i2c-hid-acpi.c \
  drivers/hid/hid-core.c drivers/hid/hid-input.c drivers/hid/hid-quirks.c drivers/hid/hid-debug.c \
  drivers/hid/hidraw.c drivers/hid/hid-multitouch.c drivers/hid/hid-generic.c \
  drivers/input/input.c drivers/input/input-compat.c drivers/input/input-mt.c \
  drivers/input/input-poller.c drivers/input/ff-core.c drivers/input/touchscreen.c \
  drivers/acpi/battery.c drivers/acpi/ac.c \
  drivers/power/supply/power_supply_core.c drivers/power/supply/power_supply_sysfs.c
# object lists of the composite modules come from upstream's makefiles via
# tools/kbuild2mk.py (gpiolib-acpi, i2c-hid, hid, i2c-core, input-core).
# several modules in one container: give each object's module_init alias its
# own name (upstream source untouched; the container calls them in order).
MULTI_i2chid := 1
# C1 simulated hardware: the same upstream objects, plus the MMIO seam and
# the LPSS/PCI models. only this family compiles with -DKLD_MMIO_SIM.
DRVSRCS_i2chidsim = $(DRVSRCS_i2chid)
BUILTIN_i2chidsim  = $(BUILTIN_i2chid)
CORELIB_i2chidsim  = $(CORELIB_i2chid)
MULTI_i2chidsim    := 1
FAMCFLAGS_i2chidsim := -DKLD_MMIO_SIM -I$(LINUX)/drivers/i2c/busses -I$(LINUX)/drivers/hid/i2c-hid $(FAMCFLAGS_i2chid)
TEST_i2chidsim     := tests/i2chid_sim.c tests/acpi_survey.c tests/i2chid_init.c tests/models/lpss_model.c tests/models/dw_i2c_model.c tests/models/pch_gpio_model.c tests/elan06fa_model.c
# ACPICA in kernel context: linux's own acpica source list for the pinned
# config, compiled with the family's CFLAGS and this worktree's KGEN headers.
# only the families that need an ACPI namespace link it; kld/acpi keeps its
# userspace copy untouched.
ACPICA_FAMILIES := i2chidsim i2chid
ACPICA_OBJNAMES := $(shell python3 -I tools/kbuild2mk.py $(LINUX)/drivers/acpi/acpica/Makefile acpi $(KGEN)/include/generated/autoconf.h)
ACPICA_OBJS := $(if $(filter $(driver),$(ACPICA_FAMILIES)),$(addprefix $(BUILD)/core/acpica/,$(ACPICA_OBJNAMES)))
# the laptop tables are not tracked: one blob generated from the capture
# directory into build/, linked only into the ACPICA families.
ACPI_TABLES ?= $HOME/Documents/vm-lab/acpi/tables
ACPICA_BLOB_SRC := $(BUILD)/acpi_blob/acpi_tables_blob.c
ACPICA_BLOB_OBJ := $(BUILD)/acpi_blob/acpi_tables_blob.o
# objects whose option is =y in the pinned config are built in. They are compiled
# without -DMODULE, so their initcalls land in .initcall sections instead of an
# init_module alias.
BUILTIN_i2chid := drivers/mfd/mfd-core.c drivers/i2c/i2c-core-acpi.c \
  drivers/acpi/resource.c drivers/acpi/utils.c drivers/acpi/property.c \
  drivers/i2c/i2c-core-smbus.c drivers/pinctrl/core.c drivers/pinctrl/pinmux.c drivers/pinctrl/pinconf.c \
  drivers/pinctrl/pinctrl-utils.c drivers/pinctrl/pinconf-generic.c \
  drivers/gpio/gpiolib.c drivers/gpio/gpiolib-devres.c drivers/gpio/gpiolib-acpi-core.c drivers/gpio/gpiolib-acpi-quirks.c \
  drivers/hid/hid-core.c drivers/hid/hid-input.c drivers/hid/hid-quirks.c drivers/hid/hid-debug.c \
  drivers/hid/hidraw.c drivers/hid/hid-generic.c drivers/input/input.c drivers/input/input-compat.c \
  drivers/input/input-mt.c drivers/input/input-poller.c drivers/input/ff-core.c drivers/input/touchscreen.c \
  drivers/power/supply/power_supply_core.c drivers/power/supply/power_supply_sysfs.c

# cfg80211's shipped-certs.c is a GENERATED source in the kernel tree (its
# makefile builds it from net/wireless/certs/*.hex). reproduce it here so the
# family builds from a freshly configured tree.
$(LINUX)/net/wireless/shipped-certs.c: $(sort $(wildcard $(LINUX)/net/wireless/certs/*.hex))
	@{ echo '#include "reg.h"'; echo 'const u8 shipped_regdb_certs[] = {'; \
	   echo | cat - $^; echo '};'; \
	   echo 'unsigned int shipped_regdb_certs_len = sizeof(shipped_regdb_certs);'; } > $@

# the BE200 (8086:272b, iwl_cfg_gl / iwl_gl_trans_cfg, device family Bz, mvm
# opmode) plus the two subsystem cores it needs. object lists are
# tools/kbuild2mk.py output for the pinned config with CONFIG_IWLWIFI=m,
# CONFIG_IWLMVM=m, CONFIG_CFG80211=m, CONFIG_MAC80211=m, debugfs/tracing off.
# LEDs are off in the pinned config, so mvm/led.c and mac80211/led.c are not
# in the list (their structs lose the led member when the option is off).
# rc80211_minstrel_ht.c is a make-variable expansion kbuild2mk.py cannot see,
# so it is added explicitly.
DRVSRCS_iwlwifi := \
  drivers/net/wireless/intel/iwlwifi/iwl-io.c \
  drivers/net/wireless/intel/iwlwifi/iwl-drv.c \
  drivers/net/wireless/intel/iwlwifi/iwl-debug.c \
  drivers/net/wireless/intel/iwlwifi/iwl-nvm-utils.c \
  drivers/net/wireless/intel/iwlwifi/iwl-phy-db.c \
  drivers/net/wireless/intel/iwlwifi/iwl-nvm-parse.c \
  drivers/net/wireless/intel/iwlwifi/iwl-dbg-tlv.c \
  drivers/net/wireless/intel/iwlwifi/iwl-trans.c \
  drivers/net/wireless/intel/iwlwifi/pcie/drv.c \
  drivers/net/wireless/intel/iwlwifi/pcie/rx.c \
  drivers/net/wireless/intel/iwlwifi/pcie/tx.c \
  drivers/net/wireless/intel/iwlwifi/pcie/trans.c \
  drivers/net/wireless/intel/iwlwifi/pcie/ctxt-info.c \
  drivers/net/wireless/intel/iwlwifi/pcie/ctxt-info-gen3.c \
  drivers/net/wireless/intel/iwlwifi/pcie/trans-gen2.c \
  drivers/net/wireless/intel/iwlwifi/pcie/tx-gen2.c \
  drivers/net/wireless/intel/iwlwifi/cfg/7000.c \
  drivers/net/wireless/intel/iwlwifi/cfg/8000.c \
  drivers/net/wireless/intel/iwlwifi/cfg/9000.c \
  drivers/net/wireless/intel/iwlwifi/cfg/22000.c \
  drivers/net/wireless/intel/iwlwifi/cfg/ax210.c \
  drivers/net/wireless/intel/iwlwifi/cfg/bz.c \
  drivers/net/wireless/intel/iwlwifi/cfg/sc.c \
  drivers/net/wireless/intel/iwlwifi/cfg/dr.c \
  drivers/net/wireless/intel/iwlwifi/fw/img.c \
  drivers/net/wireless/intel/iwlwifi/fw/notif-wait.c \
  drivers/net/wireless/intel/iwlwifi/fw/rs.c \
  drivers/net/wireless/intel/iwlwifi/fw/dbg.c \
  drivers/net/wireless/intel/iwlwifi/fw/pnvm.c \
  drivers/net/wireless/intel/iwlwifi/fw/dump.c \
  drivers/net/wireless/intel/iwlwifi/fw/regulatory.c \
  drivers/net/wireless/intel/iwlwifi/fw/paging.c \
  drivers/net/wireless/intel/iwlwifi/fw/smem.c \
  drivers/net/wireless/intel/iwlwifi/fw/init.c \
  drivers/net/wireless/intel/iwlwifi/fw/acpi.c \
  drivers/net/wireless/intel/iwlwifi/mvm/fw.c \
  drivers/net/wireless/intel/iwlwifi/mvm/mac80211.c \
  drivers/net/wireless/intel/iwlwifi/mvm/nvm.c \
  drivers/net/wireless/intel/iwlwifi/mvm/ops.c \
  drivers/net/wireless/intel/iwlwifi/mvm/phy-ctxt.c \
  drivers/net/wireless/intel/iwlwifi/mvm/mac-ctxt.c \
  drivers/net/wireless/intel/iwlwifi/mvm/utils.c \
  drivers/net/wireless/intel/iwlwifi/mvm/rx.c \
  drivers/net/wireless/intel/iwlwifi/mvm/rxmq.c \
  drivers/net/wireless/intel/iwlwifi/mvm/tx.c \
  drivers/net/wireless/intel/iwlwifi/mvm/binding.c \
  drivers/net/wireless/intel/iwlwifi/mvm/quota.c \
  drivers/net/wireless/intel/iwlwifi/mvm/sta.c \
  drivers/net/wireless/intel/iwlwifi/mvm/sf.c \
  drivers/net/wireless/intel/iwlwifi/mvm/scan.c \
  drivers/net/wireless/intel/iwlwifi/mvm/time-event.c \
  drivers/net/wireless/intel/iwlwifi/mvm/rs.c \
  drivers/net/wireless/intel/iwlwifi/mvm/rs-fw.c \
  drivers/net/wireless/intel/iwlwifi/mvm/power.c \
  drivers/net/wireless/intel/iwlwifi/mvm/coex.c \
  drivers/net/wireless/intel/iwlwifi/mvm/tt.c \
  drivers/net/wireless/intel/iwlwifi/mvm/offloading.c \
  drivers/net/wireless/intel/iwlwifi/mvm/tdls.c \
  drivers/net/wireless/intel/iwlwifi/mvm/ftm-responder.c \
  drivers/net/wireless/intel/iwlwifi/mvm/ftm-initiator.c \
  drivers/net/wireless/intel/iwlwifi/mvm/rfi.c \
  drivers/net/wireless/intel/iwlwifi/mvm/mld-key.c \
  drivers/net/wireless/intel/iwlwifi/mvm/mld-mac.c \
  drivers/net/wireless/intel/iwlwifi/mvm/link.c \
  drivers/net/wireless/intel/iwlwifi/mvm/mld-sta.c \
  drivers/net/wireless/intel/iwlwifi/mvm/mld-mac80211.c \
  drivers/net/wireless/intel/iwlwifi/mvm/ptp.c \
  drivers/net/wireless/intel/iwlwifi/mvm/time-sync.c \
  drivers/net/wireless/intel/iwlwifi/mvm/d3.c \
  net/mac80211/main.c \
  net/mac80211/status.c \
  net/mac80211/driver-ops.c \
  net/mac80211/sta_info.c \
  net/mac80211/wep.c \
  net/mac80211/aead_api.c \
  net/mac80211/wpa.c \
  net/mac80211/scan.c \
  net/mac80211/offchannel.c \
  net/mac80211/ht.c \
  net/mac80211/agg-tx.c \
  net/mac80211/agg-rx.c \
  net/mac80211/vht.c \
  net/mac80211/he.c \
  net/mac80211/s1g.c \
  net/mac80211/ibss.c \
  net/mac80211/iface.c \
  net/mac80211/link.c \
  net/mac80211/rate.c \
  net/mac80211/michael.c \
  net/mac80211/tkip.c \
  net/mac80211/aes_cmac.c \
  net/mac80211/aes_gmac.c \
  net/mac80211/fils_aead.c \
  net/mac80211/cfg.c \
  net/mac80211/ethtool.c \
  net/mac80211/rx.c \
  net/mac80211/spectmgmt.c \
  net/mac80211/tx.c \
  net/mac80211/key.c \
  net/mac80211/util.c \
  net/mac80211/parse.c \
  net/mac80211/wme.c \
  net/mac80211/chan.c \
  net/mac80211/trace.c \
  net/mac80211/mlme.c \
  net/mac80211/tdls.c \
  net/mac80211/ocb.c \
  net/mac80211/airtime.c \
  net/mac80211/eht.c \
  net/mac80211/pm.c \
  net/mac80211/wbrf.c \
  net/mac80211/rc80211_minstrel_ht.c \
  net/wireless/core.c \
  net/wireless/sysfs.c \
  net/wireless/radiotap.c \
  net/wireless/util.c \
  net/wireless/reg.c \
  net/wireless/scan.c \
  net/wireless/nl80211.c \
  net/wireless/mlme.c \
  net/wireless/ibss.c \
  net/wireless/sme.c \
  net/wireless/chan.c \
  net/wireless/ethtool.c \
  net/wireless/mesh.c \
  net/wireless/ap.c \
  net/wireless/trace.c \
  net/wireless/ocb.c \
  net/wireless/pmsr.c \
  net/wireless/shipped-certs.c
MULTI_iwlwifi := 1

# the mac80211/cfg80211 cores the second and third wifi families link. the
# iwlwifi family keeps its own inline copy (same files, same order).
WIFI_CORE_SRCS := \
  net/mac80211/main.c \
  net/mac80211/status.c \
  net/mac80211/driver-ops.c \
  net/mac80211/sta_info.c \
  net/mac80211/wep.c \
  net/mac80211/aead_api.c \
  net/mac80211/wpa.c \
  net/mac80211/scan.c \
  net/mac80211/offchannel.c \
  net/mac80211/ht.c \
  net/mac80211/agg-tx.c \
  net/mac80211/agg-rx.c \
  net/mac80211/vht.c \
  net/mac80211/he.c \
  net/mac80211/s1g.c \
  net/mac80211/ibss.c \
  net/mac80211/iface.c \
  net/mac80211/link.c \
  net/mac80211/rate.c \
  net/mac80211/michael.c \
  net/mac80211/tkip.c \
  net/mac80211/aes_cmac.c \
  net/mac80211/aes_gmac.c \
  net/mac80211/fils_aead.c \
  net/mac80211/cfg.c \
  net/mac80211/ethtool.c \
  net/mac80211/rx.c \
  net/mac80211/spectmgmt.c \
  net/mac80211/tx.c \
  net/mac80211/key.c \
  net/mac80211/util.c \
  net/mac80211/parse.c \
  net/mac80211/wme.c \
  net/mac80211/chan.c \
  net/mac80211/trace.c \
  net/mac80211/mlme.c \
  net/mac80211/tdls.c \
  net/mac80211/ocb.c \
  net/mac80211/airtime.c \
  net/mac80211/eht.c \
  net/mac80211/pm.c \
  net/mac80211/wbrf.c \
  net/mac80211/rc80211_minstrel_ht.c \
  net/wireless/core.c \
  net/wireless/sysfs.c \
  net/wireless/radiotap.c \
  net/wireless/util.c \
  net/wireless/reg.c \
  net/wireless/scan.c \
  net/wireless/nl80211.c \
  net/wireless/mlme.c \
  net/wireless/ibss.c \
  net/wireless/sme.c \
  net/wireless/chan.c \
  net/wireless/ethtool.c \
  net/wireless/mesh.c \
  net/wireless/ap.c \
  net/wireless/trace.c \
  net/wireless/ocb.c \
  net/wireless/pmsr.c \
  net/wireless/shipped-certs.c

# family 2: mediatek mt7921e on mt76. object lists from the upstream makefiles
# (mt76/Makefile, mt76/mt7921/Makefile) with CONFIG_PCI=y, CONFIG_ACPI=y,
# CONFIG_PM=y and CONFIG_MT76_DEBUGFS/trace objects as the makefiles list them.
#
DRVSRCS_mt7921e := \
  drivers/net/wireless/mediatek/mt76/mmio.c \
  drivers/net/wireless/mediatek/mt76/util.c \
  drivers/net/wireless/mediatek/mt76/trace.c \
  drivers/net/wireless/mediatek/mt76/dma.c \
  drivers/net/wireless/mediatek/mt76/mac80211.c \
  drivers/net/wireless/mediatek/mt76/debugfs.c \
  drivers/net/wireless/mediatek/mt76/eeprom.c \
  drivers/net/wireless/mediatek/mt76/tx.c \
  drivers/net/wireless/mediatek/mt76/agg-rx.c \
  drivers/net/wireless/mediatek/mt76/mcu.c \
  drivers/net/wireless/mediatek/mt76/wed.c \
  drivers/net/wireless/mediatek/mt76/pci.c \
  drivers/net/wireless/mediatek/mt76/mt76_connac_mcu.c \
  drivers/net/wireless/mediatek/mt76/mt76_connac_mac.c \
  drivers/net/wireless/mediatek/mt76/mt76_connac3_mac.c \
  drivers/net/wireless/mediatek/mt76/mt792x_core.c \
  drivers/net/wireless/mediatek/mt76/mt792x_mac.c \
  drivers/net/wireless/mediatek/mt76/mt792x_trace.c \
  drivers/net/wireless/mediatek/mt76/mt792x_debugfs.c \
  drivers/net/wireless/mediatek/mt76/mt792x_dma.c \
  drivers/net/wireless/mediatek/mt76/mt792x_acpi_sar.c \
  drivers/net/wireless/mediatek/mt76/mt7921/mac.c \
  drivers/net/wireless/mediatek/mt76/mt7921/mcu.c \
  drivers/net/wireless/mediatek/mt76/mt7921/main.c \
  drivers/net/wireless/mediatek/mt76/mt7921/init.c \
  drivers/net/wireless/mediatek/mt76/mt7921/debugfs.c \
  drivers/net/wireless/mediatek/mt76/mt7921/pci.c \
  drivers/net/wireless/mediatek/mt76/mt7921/pci_mac.c \
  drivers/net/wireless/mediatek/mt76/mt7921/pci_mcu.c \
  $(WIFI_CORE_SRCS)
FAMCFLAGS_mt7921e := -I$(LINUX)/drivers/net/wireless/mediatek/mt76 \
                     -I$(LINUX)/drivers/net/wireless/mediatek/mt76/mt7921
TEST_mt7921e := tests/mt7921e_init.c tests/wifi_svc.c tests/wifi_ctl.c
MULTI_mt7921e := 1

# family 2b: mediatek mt7925e (Wi-Fi 7, BE200-class) on the same mt76+mt792x
# stack mt7921e links: the same core and shared objects, and mt7925's own
# common+pci set from mt76/Makefile and mt76/mt7925/Makefile with
# CONFIG_PCI/ACPI/PM on. LINK-ONLY like mt7921e: no mt7925 hardware or
# emulation here.
DRVSRCS_mt7925 := \
  drivers/net/wireless/mediatek/mt76/mmio.c \
  drivers/net/wireless/mediatek/mt76/util.c \
  drivers/net/wireless/mediatek/mt76/trace.c \
  drivers/net/wireless/mediatek/mt76/dma.c \
  drivers/net/wireless/mediatek/mt76/mac80211.c \
  drivers/net/wireless/mediatek/mt76/debugfs.c \
  drivers/net/wireless/mediatek/mt76/eeprom.c \
  drivers/net/wireless/mediatek/mt76/tx.c \
  drivers/net/wireless/mediatek/mt76/agg-rx.c \
  drivers/net/wireless/mediatek/mt76/mcu.c \
  drivers/net/wireless/mediatek/mt76/wed.c \
  drivers/net/wireless/mediatek/mt76/pci.c \
  drivers/net/wireless/mediatek/mt76/mt76_connac_mcu.c \
  drivers/net/wireless/mediatek/mt76/mt76_connac_mac.c \
  drivers/net/wireless/mediatek/mt76/mt76_connac3_mac.c \
  drivers/net/wireless/mediatek/mt76/mt792x_core.c \
  drivers/net/wireless/mediatek/mt76/mt792x_mac.c \
  drivers/net/wireless/mediatek/mt76/mt792x_trace.c \
  drivers/net/wireless/mediatek/mt76/mt792x_debugfs.c \
  drivers/net/wireless/mediatek/mt76/mt792x_dma.c \
  drivers/net/wireless/mediatek/mt76/mt792x_acpi_sar.c \
  drivers/net/wireless/mediatek/mt76/mt7925/mac.c \
  drivers/net/wireless/mediatek/mt76/mt7925/mcu.c \
  drivers/net/wireless/mediatek/mt76/mt7925/main.c \
  drivers/net/wireless/mediatek/mt76/mt7925/init.c \
  drivers/net/wireless/mediatek/mt76/mt7925/debugfs.c \
  drivers/net/wireless/mediatek/mt76/mt7925/pci.c \
  drivers/net/wireless/mediatek/mt76/mt7925/pci_mac.c \
  drivers/net/wireless/mediatek/mt76/mt7925/pci_mcu.c \
  $(WIFI_CORE_SRCS)
FAMCFLAGS_mt7925 := -I$(LINUX)/drivers/net/wireless/mediatek/mt76 \
                     -I$(LINUX)/drivers/net/wireless/mediatek/mt76/mt7925
TEST_mt7925 := tests/mt7925_init.c tests/wifi_svc.c tests/wifi_ctl.c
MULTI_mt7925 := 1

# qualcomm ath12k pci (Wi-Fi 7). The object list comes from ath12k/Makefile with the pinned config's
# ACPI=y and PM=y (acpi.o, wow.o). CONFIG_ATH12K is off in the shared config, but these sources
# compile the same way the census builds them, and no other family sees them. Link only: there is no
# ath12k hardware or emulation. The MHI transport (mhi.c) is part of the driver.
DRVSRCS_ath12k := \
  drivers/net/wireless/ath/ath12k/core.c \
  drivers/net/wireless/ath/ath12k/hal.c \
  drivers/net/wireless/ath/ath12k/hal_tx.c \
  drivers/net/wireless/ath/ath12k/hal_rx.c \
  drivers/net/wireless/ath/ath12k/wmi.c \
  drivers/net/wireless/ath/ath12k/mac.c \
  drivers/net/wireless/ath/ath12k/reg.c \
  drivers/net/wireless/ath/ath12k/htc.c \
  drivers/net/wireless/ath/ath12k/qmi.c \
  drivers/net/wireless/ath/ath12k/dp.c \
  drivers/net/wireless/ath/ath12k/dp_tx.c \
  drivers/net/wireless/ath/ath12k/dp_rx.c \
  drivers/net/wireless/ath/ath12k/debug.c \
  drivers/net/wireless/ath/ath12k/ce.c \
  drivers/net/wireless/ath/ath12k/peer.c \
  drivers/net/wireless/ath/ath12k/dbring.c \
  drivers/net/wireless/ath/ath12k/hw.c \
  drivers/net/wireless/ath/ath12k/mhi.c \
  drivers/net/wireless/ath/ath12k/pci.c \
  drivers/net/wireless/ath/ath12k/dp_mon.c \
  drivers/net/wireless/ath/ath12k/fw.c \
  drivers/net/wireless/ath/ath12k/p2p.c \
  drivers/net/wireless/ath/ath12k/acpi.c \
  drivers/net/wireless/ath/ath12k/wow.c \
  $(WIFI_CORE_SRCS)
FAMCFLAGS_ath12k := -I$(LINUX)/drivers/net/wireless/ath/ath12k
TEST_ath12k := tests/ath12k_init.c tests/wifi_svc.c tests/wifi_ctl.c
MULTI_ath12k := 1

# family 2d: qualcomm ath11k pci (Wi-Fi 6). two upstream modules in one
# container: the ath11k core (ath11k-y, with pcic.o instead of ath12k's pci.c)
# and ath11k_pci (mhi.o pci.o); pci.c holds the only module_init. object lists
# from ath11k/Makefile with the pinned PM=y (wow.o); DEBUGFS, TRACING,
# TESTMODE, THERMAL and SPECTRAL are off. LINK-ONLY, same stance as ath12k.
#
DRVSRCS_ath11k := \
  drivers/net/wireless/ath/ath11k/core.c \
  drivers/net/wireless/ath/ath11k/hal.c \
  drivers/net/wireless/ath/ath11k/hal_tx.c \
  drivers/net/wireless/ath/ath11k/hal_rx.c \
  drivers/net/wireless/ath/ath11k/wmi.c \
  drivers/net/wireless/ath/ath11k/mac.c \
  drivers/net/wireless/ath/ath11k/reg.c \
  drivers/net/wireless/ath/ath11k/htc.c \
  drivers/net/wireless/ath/ath11k/qmi.c \
  drivers/net/wireless/ath/ath11k/dp.c \
  drivers/net/wireless/ath/ath11k/dp_tx.c \
  drivers/net/wireless/ath/ath11k/dp_rx.c \
  drivers/net/wireless/ath/ath11k/debug.c \
  drivers/net/wireless/ath/ath11k/ce.c \
  drivers/net/wireless/ath/ath11k/peer.c \
  drivers/net/wireless/ath/ath11k/dbring.c \
  drivers/net/wireless/ath/ath11k/hw.c \
  drivers/net/wireless/ath/ath11k/pcic.c \
  drivers/net/wireless/ath/ath11k/fw.c \
  drivers/net/wireless/ath/ath11k/p2p.c \
  drivers/net/wireless/ath/ath11k/wow.c \
  drivers/net/wireless/ath/ath11k/mhi.c \
  drivers/net/wireless/ath/ath11k/pci.c \
  $(WIFI_CORE_SRCS)
FAMCFLAGS_ath11k := -I$(LINUX)/drivers/net/wireless/ath/ath11k
TEST_ath11k := tests/ath11k_init.c tests/wifi_svc.c tests/wifi_ctl.c
MULTI_ath11k := 1

# family: mac80211_hwsim, the SIMULATED radio. unlike every other wifi family
# this one needs no hardware at all: it is a plain platform driver that
# registers two soft `wiphy`s with mac80211 and moves frames between them in
# memory, so the unmodified upstream wifi stack (cfg80211 + mac80211 + hwsim)
# can be exercised end to end in QEMU, which has no wifi nic. one source file,
# and it links the same WIFI_CORE_SRCS the pci families do.
DRVSRCS_hwsim := drivers/net/wireless/virtual/mac80211_hwsim.c $(WIFI_CORE_SRCS)
FAMCFLAGS_hwsim := -I$(LINUX)/drivers/net/wireless/virtual
# HWSIM_FLAGS: -DHWSIM_TKIP a mixed mode router, -DGROUP_KEY_WITH_MAC the old key code
FAMCFLAGS_hwsim += $(HWSIM_FLAGS)
# wifi_ctl.c is the iwlwifi family's nl80211 control code; hwsim links it for
# the picker-service test (argv "svc"), so the code a desktop iwlwifi boot
# runs is exercised against the simulated APs.
TEST_hwsim := tests/hwsim_init.c tests/wifi_ctl.c
MULTI_hwsim := 1
# CORELIB_hwsim is set next to CORELIB_iwlwifi below (it reuses that list, and
# an immediate := here would expand to nothing: CORELIB_iwlwifi is assigned
# further down).

# family 3: realtek rtw89 pci, 8852be and 8852ce chips. object lists from
# rtw89/Makefile with CONFIG_PM=y (wow.o) and no CONFIG_RTW89_DEBUG.
DRVSRCS_rtw89 := \
  drivers/net/wireless/realtek/rtw89/core.c \
  drivers/net/wireless/realtek/rtw89/mac80211.c \
  drivers/net/wireless/realtek/rtw89/mac.c \
  drivers/net/wireless/realtek/rtw89/mac_be.c \
  drivers/net/wireless/realtek/rtw89/phy.c \
  drivers/net/wireless/realtek/rtw89/phy_be.c \
  drivers/net/wireless/realtek/rtw89/fw.c \
  drivers/net/wireless/realtek/rtw89/cam.c \
  drivers/net/wireless/realtek/rtw89/efuse.c \
  drivers/net/wireless/realtek/rtw89/efuse_be.c \
  drivers/net/wireless/realtek/rtw89/regd.c \
  drivers/net/wireless/realtek/rtw89/sar.c \
  drivers/net/wireless/realtek/rtw89/coex.c \
  drivers/net/wireless/realtek/rtw89/ps.c \
  drivers/net/wireless/realtek/rtw89/chan.c \
  drivers/net/wireless/realtek/rtw89/ser.c \
  drivers/net/wireless/realtek/rtw89/acpi.c \
  drivers/net/wireless/realtek/rtw89/util.c \
  drivers/net/wireless/realtek/rtw89/wow.c \
  drivers/net/wireless/realtek/rtw89/rtw8852b_common.c \
  drivers/net/wireless/realtek/rtw89/rtw8852b.c \
  drivers/net/wireless/realtek/rtw89/rtw8852b_table.c \
  drivers/net/wireless/realtek/rtw89/rtw8852b_rfk.c \
  drivers/net/wireless/realtek/rtw89/rtw8852b_rfk_table.c \
  drivers/net/wireless/realtek/rtw89/rtw8852be.c \
  drivers/net/wireless/realtek/rtw89/rtw8852c.c \
  drivers/net/wireless/realtek/rtw89/rtw8852c_table.c \
  drivers/net/wireless/realtek/rtw89/rtw8852c_rfk.c \
  drivers/net/wireless/realtek/rtw89/rtw8852c_rfk_table.c \
  drivers/net/wireless/realtek/rtw89/rtw8852ce.c \
  drivers/net/wireless/realtek/rtw89/pci.c \
  drivers/net/wireless/realtek/rtw89/pci_be.c \
  $(WIFI_CORE_SRCS)
FAMCFLAGS_rtw89 := -I$(LINUX)/drivers/net/wireless/realtek/rtw89
TEST_rtw89 := tests/rtw89_init.c tests/wifi_svc.c tests/wifi_ctl.c
MULTI_rtw89 := 1

# drm family. The upstream drm core, the kms and shmem helpers, the dma-buf and sync_file subsystem
# and the tiny cirrus driver, all unmodified. The object lists are generated by tools/kbuild2mk.py
# from upstream's own makefiles, against this worktree's kgen config, so they match what the real
# build compiles.
DRM_DRM_OBJS   := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/Makefile drm $(KGEN)/include/generated/autoconf.h)
DRM_KMS_OBJS   := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/Makefile drm_kms_helper $(KGEN)/include/generated/autoconf.h)
DRM_SHMEM_OBJS := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/Makefile drm_shmem_helper $(KGEN)/include/generated/autoconf.h)
DRM_TINY_OBJS  := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/tiny/Makefile obj $(KGEN)/include/generated/autoconf.h)
DRM_QUIRK_OBJS := $(filter drm_panel_orientation_quirks.o,$(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/Makefile obj $(KGEN)/include/generated/autoconf.h))
DMABUF_OBJS    := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/dma-buf/Makefile obj $(KGEN)/include/generated/autoconf.h)
DRVSRCS_drmcirrus := $(addprefix drivers/gpu/drm/,$(patsubst %.o,%.c,$(DRM_DRM_OBJS) $(DRM_KMS_OBJS) $(DRM_SHMEM_OBJS) $(DRM_QUIRK_OBJS))) \
  $(addprefix drivers/gpu/drm/tiny/,$(patsubst %.o,%.c,$(DRM_TINY_OBJS))) \
  $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS)))
# dma-buf and sync_file are obj-y (built-in) in the pinned config, and
# dma-buf.c uses __exitcall, which upstream only defines without -DMODULE.
# compile that subsystem exactly like the real built-in build; cirrus itself
# keeps -DMODULE so its module_init produces the container entry alias.
BUILTIN_drmcirrus := $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS)))
# several modules in one container: each object's module_init alias gets its
# own name, the harness calls the driver's entry.
MULTI_drmcirrus := 1
# the legacy VGA port override in shim-include/asm/io.h is opt-in per family:
# it must not change what the network or touchpad containers compile.
FAMCFLAGS_drmcirrus := -DKLD_DRM_PORTIO
TEST_drmcirrus := tests/drmcirrus_init.c
DRMCLIENT_drmcirrus := drm/kdrm_client.c drm/kdrm_uapi.c drm/kdrm_fence.c
# the drm userspace test program is ordinary musl code
APPTEST_drmcirrus := tests/dri_app.c

# family 5: bochs (d3). the same unmodified drm core/kms helpers, plus the
# ttm core, drm_gem_vram_helper and drm_gem_ttm_helper the tiny bochs driver
# selects, and bochs itself. object lists from upstream's makefiles.
DRM_VRAM_OBJS       := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/Makefile drm_vram_helper $(KGEN)/include/generated/autoconf.h)
DRM_TTM_HELPER_OBJS := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/Makefile drm_ttm_helper $(KGEN)/include/generated/autoconf.h)
DRM_TTM_OBJS        := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/ttm/Makefile ttm $(KGEN)/include/generated/autoconf.h)
DRVSRCS_bochs := $(addprefix drivers/gpu/drm/,$(patsubst %.o,%.c,$(DRM_DRM_OBJS) $(DRM_KMS_OBJS) $(DRM_QUIRK_OBJS) $(DRM_VRAM_OBJS) $(DRM_TTM_HELPER_OBJS))) \
  $(addprefix drivers/gpu/drm/ttm/,$(patsubst %.o,%.c,$(DRM_TTM_OBJS))) \
  drivers/gpu/drm/tiny/bochs.c \
  $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS)))
BUILTIN_bochs := $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS)))
MULTI_bochs := 1
# family 6: i915 (d4, display only). its own config snapshot (config/i915.config
# -> build/kgen-i915). drm core + kms + display helpers + buddy + ttm + the
# whole upstream i915 module (i915-y, gt-y, gem-y lists from its makefile),
# unmodified.
ifeq ($(driver),i915)
I915_OBJS := $(sort $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/i915/Makefile i915 $(KGEN)/include/generated/autoconf.h) \
                    $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/i915/Makefile gt $(KGEN)/include/generated/autoconf.h) \
                    $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/i915/Makefile gem $(KGEN)/include/generated/autoconf.h))
DRM_DISP_OBJS := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/display/Makefile drm_display_helper $(KGEN)/include/generated/autoconf.h)
DRM_TTM_OBJS_I := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/ttm/Makefile ttm $(KGEN)/include/generated/autoconf.h)
endif
DRVSRCS_i915 := $(addprefix drivers/gpu/drm/,$(patsubst %.o,%.c,$(DRM_DRM_OBJS) $(DRM_KMS_OBJS) $(DRM_QUIRK_OBJS) drm_buddy.o drm_mipi_dsi.o)) \
  $(addprefix drivers/gpu/drm/display/,$(patsubst %.o,%.c,$(DRM_DISP_OBJS))) \
  $(addprefix drivers/gpu/drm/ttm/,$(patsubst %.o,%.c,$(DRM_TTM_OBJS_I))) \
  $(addprefix drivers/gpu/drm/i915/,$(patsubst %.o,%.c,$(filter-out $$%,$(I915_OBJS)))) \
  $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS)))
BUILTIN_i915 := $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS)))
MULTI_i915 := 1
TEST_i915 := tests/i915_init.c tests/i915_d44dump.c drm/i915_share.c drm/i915_health.c drm/i915_gtt.c
DRMCLIENT_i915 := drm/kdrm_client.c drm/kdrm_uapi.c drm/kdrm_render.c drm/kdrm_fence.c drm/i915_kapi.c drm/i915_model.c drm/i915_model_regs.c drm/i915_model_guc.c drm/i915_model_tables.c drm/i915_model_aux.c drm/i915_model_phy.c drm/i915_model_irq.c
# the /dev/dri test program is ordinary musl code; its checks are written for
# what the i915 family serves today (no buffer mapping yet, see its header).
#
APPTEST_i915 := tests/i915_dri_app.c
# KLD_MMIO_SIM: every driver mmio access goes through lx_mmio_read/write
# (kld/drm/i915_model.c), a plain accessor unless argv says model:.
# KLD_DRM_PORTIO: i915 touches the legacy vga ports (intel_vga.c); the broker
# refuses them for a family without legacy_vga 1 (in reads 0xff, out is
# dropped), instead of a #GP in ring 3.
FAMCFLAGS_i915 := -fno-pie -DI915 -I$(LINUX)/drivers/gpu/drm/i915 -DKLD_MMIO_SIM -DKLD_MMIO_SIM_IOMAP -DKLD_DRM_PORTIO

# ttm_pool.c's inline asm needs absolute addresses ("i" constraints): this
# family's objects are built -fno-pie (the toolchain defaults to pie); the
# other families keep the default.
FAMCFLAGS_bochs := -fno-pie
TEST_bochs := tests/bochs_init.c
DRMCLIENT_bochs := drm/kdrm_client.c drm/kdrm_uapi.c drm/kdrm_fence.c
APPTEST_bochs := tests/dri_app.c

# family 7: virtio_gpu (QEMU -device virtio-gpu-pci). QEMU cannot emulate
# Intel's 3D engine, so this is the only GPU whose real drawing path a QEMU
# boot can exercise: the UNMODIFIED upstream virtio-gpu driver (KMS + GEM +
# render node + the 3D submit/execbuffer ioctls) on the same upstream drm core
# the cirrus/bochs/i915 families already prove, plus the virtio PCI transport
# and the virtio dma-buf flavour its PRIME export selects. object lists come
# from upstream's own makefiles via kbuild2mk.py, like every other family.
#
VIRTGPU_OBJS := $(shell python3 tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/virtio/Makefile virtio-gpu $(KGEN)/include/generated/autoconf.h)
DRVSRCS_virtio_gpu := $(addprefix drivers/gpu/drm/,$(patsubst %.o,%.c,$(DRM_DRM_OBJS) $(DRM_KMS_OBJS) $(DRM_SHMEM_OBJS) $(DRM_QUIRK_OBJS))) \
  $(addprefix drivers/gpu/drm/virtio/,$(patsubst %.o,%.c,$(filter-out $$%,$(VIRTGPU_OBJS)))) \
  drivers/virtio/virtio.c drivers/virtio/virtio_ring.c \
  drivers/virtio/virtio_anchor.c drivers/virtio/virtio_pci_modern_dev.c \
  drivers/virtio/virtio_pci_modern.c drivers/virtio/virtio_pci_common.c \
  drivers/virtio/virtio_dma_buf.c \
  $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS)))
# dma-buf, sync_file and virtio_dma_buf are obj-y/-selected (built-in) in this
# family's config, and dma-buf.c uses __exitcall, which upstream only defines
# without -DMODULE. compile that subsystem exactly like the real built-in build;
# virtio-gpu and the virtio transport keep -DMODULE so their module_init aliases
# become the container entries.
BUILTIN_virtio_gpu := $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS))) \
  drivers/virtio/virtio_dma_buf.c
# several module entries in one container: the drm core, the virtio bus, the
# virtio-pci transport, then the gpu driver.
MULTI_virtio_gpu := 1
# virtio_ring's non-DMA path hands virt_to_phys(vring) to the device; in a
# container that must be the broker's bus address, not the VA. The GPU family
# boots with iommu_platform=on so the ring takes the DMA-API path anyway, but
# the mapping is right with or without it.
FAMCFLAGS_virtio_gpu := -DKLD_PHYS_BUS
# -DKLD_SGDBG prints every sg map with its bus addresses (lx_dma.c): the
# diagnostic that found the zero-length-descriptor bug. Off by default; add it
# to FAMCFLAGS_virtio_gpu when tracing the DMA path.
TEST_virtio_gpu := tests/virtio_gpu_init.c
DRMCLIENT_virtio_gpu := drm/kdrm_client.c drm/kdrm_uapi.c drm/kdrm_render.c drm/kdrm_fence.c drm/virtio_gpu_cpu.c
APPTEST_virtio_gpu := tests/dri_app.c

# family 8: nouveau, in its own file.
include nouveau.mk


ifneq ($(DRVSRCS_$(driver)),)
DRV_SRCS  := $(addprefix $(LINUX)/,$(DRVSRCS_$(driver)))
DRV_OBJS  := $(patsubst $(LINUX)/%.c,$(BUILD)/driver/%.o,$(DRV_SRCS))
DRVDIR    := $(LINUX)
else
ifeq ($(DRVDIR),)
ifneq ($(TEST_$(driver)),)
DRV_SRCS  :=
DRV_OBJS  :=
DRVDIR    := $(LINUX)
else
$(error unknown driver '$(driver)' - add DRVDIR_$(driver) or DRVSRCS_$(driver) to this Makefile)
endif
else
DRV_SRCS  := $(wildcard $(DRVDIR)/*.c)
DRV_OBJS  := $(patsubst $(DRVDIR)/%.c,$(BUILD)/driver/%.o,$(DRV_SRCS))
endif
endif

# IMPORTED UPSTREAM CORES: unmodified linux .c files the family links in
# instead of a shim rewrite (paths relative to the vendored tree). they are
# compiled exactly like driver files and counted in their own census column.
#
# the shim itself (lx_net.c) uses BQL, so that core is in every container. the
# offload registry helpers in lx_netdev.c live on net_hotdata.offload_base, so
# its upstream definition is in every container too; a later import of
# net/core/gso.c/gro.c then shares the one list.
CORES_ALL    := lib/dynamic_queue_limits.c arch/x86/lib/hweight.S net/core/hotdata.c
CORES_e1000e :=

# regmap is the driver core subsystem. This links the real, unmodified drivers/base/regmap core, the
# three cache backends it selects at runtime, and the maple tree that the newest backend calls (rbtree
# is already in CORELIB_COMMON). The container has no debugfs, so these objects are compiled with
# CONFIG_DEBUG_FS undefined (lx_undef_regmap.h).
REGMAP_SRCS := drivers/base/regmap/regmap.c drivers/base/regmap/regcache.c \
               drivers/base/regmap/regcache-flat.c \
               drivers/base/regmap/regcache-rbtree.c \
               drivers/base/regmap/regcache-maple.c
REGMAP_LIBS := lib/maple_tree.c
# every family whose CORELIB list contains REGMAP_SRCS (i2chid and everything
# that reuses CORELIB_i2chid): apitest/hidsim/tplogic reuse it too, so the hand
# lx_regmap.c must be filtered out for them as well or the link fails with
# multiple definitions.
REGMAP_FAMILIES := i2chid i2chidsim regmaptest apitest hidsim tplogic sndhda sof

# REAL SKB CORE (DDE stage 2)
# net/core/skbuff.c + gso.c + tso.c + hotdata.c, the generic skb/netdevice
# helper core. the hand skb half of lx_net.c is compiled out for these
# families (KLD_SKB_UPSTREAM); netdev, NAPI, BQL, ethtool and the broker ring
# stay hand-written. lib/rcuref.c provides rcuref_get_slowpath; xarray/rbtree
# are the skb extension/tso helpers those files use.
SKB_CORE_SRCS := net/core/skbuff.c net/core/gso.c net/core/tso.c \
                 net/core/hotdata.c
SKB_CORE_LIBS := lib/xarray.c lib/radix-tree.c lib/rbtree.c lib/rcuref.c
SKB_UPCORE_FAMILIES := btusb e1000e iwlwifi mt7921e mt7925 ath11k ath12k rtw89 hwsim skbtest

# REAL TIMER WHEEL (DDE stage 3a)
# the unmodified kernel/time/timer.c timer wheel plus lib/timerqueue.c. only
# families that also get the KLD_TIMER_UPSTREAM build view may link it: timer.c
# defines timer_list, mod_timer/add_timer_on/timer_delete_sync, msleep and
# schedule_timeout, and the hand lx_work.c/lx_time.c/lx_sync.c halves compile
# themselves out under that define. -- comment in lx_timerup.c is the rest of
# the bottom layer (softirq, tick thread, one-cpu tmigr).
TIMER_CORE_SRCS := kernel/time/timer.c lib/timerqueue.c
TIMER_UPCORE_FAMILIES := e1000e i2chid iwlwifi mt7921e mt7925 ath11k ath12k rtw89 hwsim timertest wqtest hrtimertest usbxhci btusb blocktest virtio_blk usb_storage usbnet ahci sndusb usbserial uvc

# REAL WORKQUEUE (DDE stage 3b)
# the unmodified kernel/workqueue.c core (built-in: it has __setup and __init
# stages) plus the ida/idr it allocates worker ids and pool ids from (e1000e
# does not carry lib/idr.c otherwise; $(sort) dedups it elsewhere). only the
# families in WQ_UPCORE_FAMILIES may link it: workqueue.c defines schedule_work
# and friends, which the hand lx_work.c half compiles out under
# -DKLD_WQ_UPSTREAM. the bottom layer (1-cpu topology, housekeeping, scheduler
# hooks) is lx_wqbase.c.
WQ_CORE_SRCS := kernel/workqueue.c lib/idr.c
WQ_UPCORE_FAMILIES := e1000e i2chid iwlwifi mt7921e mt7925 ath11k ath12k rtw89 hwsim wqtest usbxhci btusb blocktest virtio_blk usb_storage usbnet ahci sndusb usbserial uvc

# REAL HRTIMERS (DDE stage 3c)
# the unmodified kernel/time/hrtimer.c, built in the LOW-RES view: the container
# has no clock-event device, so the periodic tick thread (lx_timerup.c) is the
# only thing that advances time and hrtimer_run_queues() expires whatever became
# due. hrtimer.c defines hrtimer_init/start/cancel/forward and the nanosleep
# path, so the hand lx_hrtimer.c (same symbols, weaker semantics) is filtered
# out for these families. the bottom layer (tick/clock-event answers, per-cpu
# retrigger fan-out, timespec copy helpers) is in lx_hrtimerup.c.
HRT_CORE_SRCS := kernel/time/hrtimer.c
HRT_UPCORE_FAMILIES := e1000e i2chid iwlwifi mt7921e mt7925 ath11k ath12k rtw89 hwsim timertest wqtest hrtimertest btusb usbnet

# REAL SEQ_FILE (DDE stage 4a)
# the unmodified fs/seq_file.c "synthetic files" helper library, plus the real
# fs/d_path.c its seq_path/seq_dentry call and lib/hexdump.c for seq_hex_dump.
# input-core and hid register /proc entries whose show() callbacks use
# seq_printf/seq_write/single_open; the entries are inert in the container
# (lx_proc.c), but the code behind them is now the real thing instead of an
# abort stub. the bottom layer (iov_iter copy, num_to_str, names_cachep and the
# two dcache seqlocks) is lx_seqbase.c.
# apitest is deliberately NOT here: it links the crypto shim, whose own
# seq_printf stands in for the crypto /proc file (it has no procfs either).
#
SEQ_CORE_SRCS := fs/seq_file.c fs/d_path.c lib/hexdump.c
SEQ_UPCORE_FAMILIES := i2chid i2chidsim hidsim tplogic seqtest iwlwifi mt7921e mt7925 ath11k ath12k rtw89 hwsim

# REAL FIRMWARE LOADER (DDE stage 4b)
# the unmodified drivers/base/firmware_loader/main.c replaces the hand-written
# lx_firmware.c for the families that actually request firmware (the Wi-Fi
# drivers), so the real fw_path search, ".."-rejection, partial-read, nowait
# worker and release paths run instead of a 160-line reimplementation. built-in
# (no -DMODULE: fs_initcall(firmware_class_init) must exist) and in the
# container-only view from lx_undef_fw.h (no FW_CACHE/PM/reboot/syscore). the
# bottom layer (the ONE file read, names_cachep, inert creds) is lx_fwbase.c.
#
FW_LOADER_SRCS := drivers/base/firmware_loader/main.c
FW_LOADER_FAMILIES := iwlwifi mt7921e mt7925 ath11k ath12k rtw89 hwsim fwtest

# CORE LIBRARY: unmodified upstream files linked into the families that need
# them. paths are relative to LINUX, exactly like the driver list; no copy of
# an upstream file lives in this repo.
CORELIB_COMMON := lib/ctype.c lib/find_bit.c lib/bitmap.c lib/bsearch.c \
                  lib/sort.c lib/math/gcd.c lib/kstrtox.c lib/string_helpers.c \
                  lib/crc32.c lib/rbtree.c lib/siphash.c lib/once.c net/ethernet/eth.c \
                  net/core/flow_dissector.c drivers/nvmem/core.c
# lib/scatterlist.c is not in this common list. No object in i2chid or hidsim uses
# sg_*. The crypto and drm families that do use scatterlists list it themselves.
CORELIB_STORE  := lib/xarray.c lib/idr.c lib/radix-tree.c lib/kfifo.c \
                  lib/kobject.c lib/klist.c kernel/notifier.c \
                  drivers/base/devres.c
CORELIB_e1000e := lib/find_bit.c lib/bitmap.c lib/crc32.c net/ethernet/eth.c lib/nlattr.c net/core/flow_dissector.c lib/siphash.c lib/once.c
# lib/xarray.c, lib/radix-tree.c and drivers/base/devres.c replace generated stubs.
# They provide xas_find, __devm_add_action and the real devm_* family. The wifi and
# drm families link the same upstream objects, so this is the same code.
CORELIB_e1000e += lib/xarray.c lib/radix-tree.c drivers/base/devres.c
# devm_alloc_etherdev_mqs()/devm_register_netdev() are net/devres.c, not
# net/ethernet/eth.c: ethernet probes that allocate their net_device through
# devres need this small real file (it is the reason the symbol was an
# auto-stub in the r8169 census). Its bottom layer is the devres core above
# plus the shim's alloc_etherdev_mqs/free_netdev/register_netdev.
CORELIB_e1000e += net/devres.c
# the nvmem consumer core: device_get_mac_address() calls nvmem_get_mac_address()
# whenever the firmware node has no mac-address property - the normal case on a
# PC - and nvmem_cell_get/read/put were aborting stubs. The unmodified core
# answers -ENOENT with no provider/lookup, exactly as upstream does, instead of
# killing the container. Its bottom layer is kernel/notifier.c (blocking
# chains), lib/kstrtox.c (kstrtobool) and lib/idr.c (the cell/device ids), all
# unmodified cores the wifi families already link.
CORELIB_e1000e += drivers/nvmem/core.c kernel/notifier.c lib/kstrtox.c \
                  lib/idr.c lib/ctype.c
# r8169 links the real libphy, because its probe calls phylib directly (phy_connect_direct, phy_start,
# the mdio bus, phy_ethtool_*). gen_stubs cannot stub four of those (phy_do_ioctl_running,
# phy_ethtool_{get,set}_link_ksettings, phy_ethtool_nway_reset), since they are address-taken data.
CORELIB_r8169  := $(CORELIB_e1000e) \
                  drivers/net/phy/phy.c drivers/net/phy/phy-c45.c \
                  drivers/net/phy/phy-core.c drivers/net/phy/phy_device.c \
                  drivers/net/phy/mdio_bus.c drivers/net/phy/mdio_device.c \
                  drivers/net/phy/mdio-boardinfo.c drivers/net/phy/mdio_devres.c \
                  drivers/net/phy/phy_link_topology.c drivers/net/phy/linkmode.c \
                  drivers/net/phy/stubs.c
CORELIB_igc    := $(CORELIB_e1000e) drivers/net/mii.c
CORELIB_SEQ    := lib/seq_buf.c fs/seq_file.c
CORELIB_i2chid := $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE) \
                  $(REGMAP_SRCS) $(REGMAP_LIBS) $(CORELIB_SEQ)
# sndhda: the unmodified ALSA core (sound/core, no info.c: no procfs in the
# container) and the hd-audio core (sound/hda) the controller and the codec
# drivers are written against, plus the regmap core the hda codec register view
# uses, the scatterlist/genalloc helpers the dma-buffer allocator calls, and
# the device/kobject/devres store every driver core needs.
CORELIB_sndhda := $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE) \
                  lib/scatterlist.c lib/genalloc.c \
                  $(REGMAP_SRCS) $(REGMAP_LIBS) \
                  sound/core/init.c sound/core/sound.c sound/core/memory.c \
                  sound/core/control.c sound/core/misc.c sound/core/device.c \
                  sound/core/vmaster.c sound/core/ctljack.c sound/core/jack.c \
                  sound/core/pcm.c sound/core/pcm_native.c sound/core/pcm_lib.c \
                  sound/core/pcm_misc.c sound/core/pcm_memory.c \
                  sound/core/memalloc.c \
                  sound/hda/hda_bus_type.c sound/hda/hdac_bus.c \
                  sound/hda/hdac_device.c sound/hda/hdac_sysfs.c \
                  sound/hda/hdac_regmap.c sound/hda/hdac_controller.c \
                  sound/hda/hdac_stream.c sound/hda/array.c \
                  sound/hda/hdmi_chmap.c sound/hda/trace.c
# sof: the same sound/core + sound/hda cores sndhda links, plus the HDA ext
# core the HDA-link path selects (SND_HDA_EXT_CORE), the offload compressor the
# SOF pcm path references, the xtensa DSP-arch ops (sof_xtensa_arch_ops is a
# DATA object hda-common-ops.o holds a pointer to), lib/uuid.c (guid_null, a
# DATA object ipc3-topology.o holds a pointer to), and the seq_file/scatterlist
# helpers the ASoC component/card registries walk. the ASoC core's DMI naming
# (soc-core.c append_dmi_string) needs dmi_available as real data too; it is
# added in lx_data.c (the shim already answers dmi_get_system_info).
CORELIB_sof := $(CORELIB_COMMON) lib/nlattr.c $(CORELIB_STORE) lib/uuid.c \
               lib/scatterlist.c lib/genalloc.c lib/seq_buf.c fs/seq_file.c \
               $(REGMAP_SRCS) $(REGMAP_LIBS) \
               sound/core/init.c sound/core/sound.c sound/core/memory.c \
               sound/core/control.c sound/core/misc.c sound/core/device.c \
               sound/core/vmaster.c sound/core/ctljack.c sound/core/jack.c \
               sound/core/pcm.c sound/core/pcm_native.c sound/core/pcm_lib.c \
               sound/core/pcm_misc.c sound/core/pcm_memory.c \
               sound/core/memalloc.c sound/core/compress_offload.c \
               sound/hda/hda_bus_type.c sound/hda/hdac_bus.c \
               sound/hda/hdac_device.c sound/hda/hdac_sysfs.c \
               sound/hda/hdac_regmap.c sound/hda/hdac_controller.c \
               sound/hda/hdac_stream.c sound/hda/array.c \
               sound/hda/hdmi_chmap.c sound/hda/trace.c \
               sound/hda/ext/hdac_ext_bus.c sound/hda/ext/hdac_ext_controller.c \
               sound/hda/ext/hdac_ext_stream.c \
               sound/soc/codecs/hdac_hda.c \
               sound/soc/sof/xtensa/core.c
# the crypto core walks scatterlists, and apitest has its own sg_* test.
CORELIB_iwlwifi := $(CORELIB_COMMON) lib/rhashtable.c lib/nlattr.c lib/scatterlist.c \
                   $(CORELIB_STORE) $(CORELIB_SEQ)
# rtl8139 (QEMU -device rtl8139, the 8139C+ rev 0x20), e1000 (8086:100e, QEMU's
# 82540EM), igb (8086:10c9, the 82576) and virtio-net (1af4:1000) all reuse the
# ethernet core set. lib/bitrev.c is deliberately NOT linked: byte_rev_table is
# real DATA in lx_data.c for every family, so linking the file duplicates it
# (the shim has no bitrev8 function of its own - the table is the whole file).
# drivers/net/mii.c is the generic MII register helper set the intel/realtek
# probes call.
CORELIB_rtl8139 := $(CORELIB_e1000e) drivers/net/mii.c drivers/net/phy/mdio_devres.c
CORELIB_e1000   := $(CORELIB_e1000e) drivers/net/mii.c
CORELIB_igb     := $(CORELIB_e1000e) drivers/net/mii.c
# pcnet32 is an old mii-transceiver nic: the same ethernet core plus the generic
# mii helper set (mii_ethtool_*, mii_link_ok, mii_nway_restart).
CORELIB_pcnet32 := $(CORELIB_e1000e) drivers/net/mii.c
# ne2k-pci is a plain nic driver on the shared ethernet core (no mii: it does
# not talk to a phylib transceiver).
CORELIB_ne2k_pci := $(CORELIB_e1000e)
# vmxnet3 allocates its rx buffers from a page pool, which its own Kconfig
# selects upstream (config VMXNET3 ... select PAGE_POOL). net/core/page_pool.c
# is the real implementation; CONFIG_PAGE_POOL comes from config/vmxnet3.config
# (this family's own KGEN snapshot), so the shim and the driver agree on
# struct net_device.page_pools.
CORELIB_vmxnet3 := $(CORELIB_e1000e) net/core/page_pool.c
# virtio-net: the ethernet address helpers plus the scatterlist/sort helpers the
# virtio ring and net driver use; no mii (it has no PHY). drivers/base/devres.c
# is the same core every other family links: lx_devm_res.c (generic, compiled
# into all containers) calls its devres_destroy from __devm_release_region.
#
CORELIB_virtio_net := $(CORELIB_COMMON) lib/crc32.c lib/scatterlist.c \
                      net/ethernet/eth.c lib/nlattr.c lib/bitmap.c \
                      drivers/base/devres.c
# usb/xhci: the kobject/klist/notifier device model, the xarray/ida the
# workqueue and the hcd's bus-id allocation use, the string helpers the
# device names printk, and seq_file for the (inert) devices file. the rest of
# the usb core's helpers are shim functions (lx_emul/kimpl) or upstream cores
# the other families already link.
# usbhid's transport is a usb_driver whose hid-core/hid-input/hid-generic and
# the input core are shared with the i2chid/hidsim families; the pinned config
# has CONFIG_USB_HIDDEV and CONFIG_HID_PID, so hiddev.c/hid-pidff.c are in the
# usbhid module. the hash string helpers and kfifo are what hid-core/hidraw
# and the input core link in those families.
CORELIB_usbxhci := $(CORELIB_COMMON) lib/ctype.c lib/kobject.c lib/klist.c \
                   kernel/notifier.c drivers/base/devres.c lib/nlattr.c \
                   $(CORELIB_STORE) $(CORELIB_SEQ) fs/nls/nls_base.c \
                   lib/rhashtable.c lib/string_helpers.c lib/kfifo.c \
                   lib/kstrtox.c lib/math/gcd.c lib/sort.c lib/seq_buf.c
# sndusb: the usb core's library set above (the xhci/usb core symbols) plus the
# ALSA core the sndhda family links, with rawmidi + hwdep (snd-usb-audio selects
# them for MIDI interfaces and the mixer hwdep). lib/bitrev.c is deliberately
# NOT linked: byte_rev_table is real DATA in lx_data.c and bitrev8() is an
# inline over it (pcm.c only uses it for DSD). no sound/hda: this family has no
# HDA controller.
CORELIB_sndusb := $(CORELIB_usbxhci) \
                  sound/core/init.c sound/core/sound.c sound/core/memory.c \
                  sound/core/control.c sound/core/misc.c sound/core/device.c \
                  sound/core/vmaster.c sound/core/ctljack.c sound/core/jack.c \
                  sound/core/pcm.c sound/core/pcm_native.c sound/core/pcm_lib.c \
                  sound/core/pcm_misc.c sound/core/pcm_memory.c \
                  sound/core/memalloc.c sound/core/rawmidi.c sound/core/hwdep.c
# usbserial: the usb core's library set plus the TTY core objects the family
# compiles (TTYCORE_SRCS above). no ALSA, no HID. lib/llist.c is the TTY
# buffer's free list (tty_buffer.c pops from it on every flip).
CORELIB_usbserial := $(CORELIB_usbxhci) $(TTYCORE_SRCS) lib/llist.c
# btusb: the same usb core object set minus the HID/input halves it does not use,
# plus what the bluetooth transport links: the CRC16 the HCI packet framing
# checks, and the crypto the mgmt/EIR helpers pull in through the HCI headers
# (the core never runs its initcalls here, so only the symbols must resolve).
# the bt protocol libraries also allocate their firmware through the real
# firmware loader, which the wifi families already link the same way.
CORELIB_btusb := $(CORELIB_COMMON) lib/ctype.c lib/kobject.c lib/klist.c \
                 kernel/notifier.c drivers/base/devres.c lib/nlattr.c \
                 $(CORELIB_STORE) $(CORELIB_SEQ) fs/nls/nls_base.c \
                 lib/rhashtable.c lib/string_helpers.c lib/kfifo.c \
                 lib/kstrtox.c lib/math/gcd.c lib/sort.c lib/seq_buf.c \
                 lib/crc16.c net/core/sock.c net/core/datagram.c
# virtio.c allocates its device index from an IDA (ida_alloc in
# virtio_register_device), so the real ida/idr core and the xarray it is built
# on are linked. xarray.o owns the radix_tree_node slab cache, which
# lib/radix-tree.c provides (the same pair the wifi families link).
CORELIB_virtio_net += lib/idr.c lib/xarray.c lib/radix-tree.c
# virtio-blk: the virtio transport's cores (same as virtio-net) plus the block
# core's device-model edges - the kobject/klist/notifier store gendisk's class
# and set_capacity_and_notify's uevent walk, devres (register_blkdev and the
# queue's managed resources), kstrtox/nlattr the sysfs attrs parse, the
# xarray/sbitmap/blk-mq tag machinery, group_cpus (the queue map), and
# mempool/scatterlist (bio pools and the virtio ring). this is exactly
# blocktest's CORELIB list plus the ida/xarray virtio.c needs.
CORELIB_virtio_blk := $(CORELIB_COMMON) $(CORELIB_STORE) lib/nlattr.c \
                      lib/kstrtox.c lib/ctype.c lib/kfifo.c \
                      lib/string_helpers.c lib/math/gcd.c lib/sort.c \
                      lib/seq_buf.c lib/scatterlist.c mm/mempool.c \
                      lib/crc32.c lib/group_cpus.c lib/sbitmap.c \
                      lib/llist.c lib/once.c lib/percpu-refcount.c \
                      lib/percpu_counter.c
# usb-storage: the usbxhci core set (usbcore + xhci's device-model edges) plus
# what the SCSI mid layer and sd_mod link: the kobject/klist store the SCSI host
# class and the sd disk class sit on, the bsg/sg/dma pool users (mempool,
# scatterlist), the tag machinery (sbitmap/llist), and - new here - the real
# fs/buffer.c's buffer-head bottom layer is NOT needed (no filesystem), but the
# block core's own edges (group_cpus, percpu-refcount) are, exactly as
# virtio_blk's list. mempool.c provides mempool_alloc_pages/free_pages (sd's
# page pool) that blocktest left stubbed.
CORELIB_usb_storage := $(CORELIB_COMMON) lib/ctype.c lib/kobject.c lib/klist.c \
                       kernel/notifier.c drivers/base/devres.c lib/nlattr.c \
                       $(CORELIB_STORE) $(CORELIB_SEQ) fs/nls/nls_base.c \
                       lib/rhashtable.c lib/string_helpers.c lib/kfifo.c \
                       lib/kstrtox.c lib/math/gcd.c lib/sort.c lib/seq_buf.c \
                       lib/scatterlist.c mm/mempool.c lib/crc32.c \
                       lib/group_cpus.c lib/sbitmap.c lib/llist.c lib/once.c \
                        lib/percpu-refcount.c lib/percpu_counter.c
# usb-net: the usbxhci core (usbcore + xhci's device-model edges) plus the
# generic ethernet core and mii helpers usbnet/cdc_ether call (mii_ethtool_*,
# mii_link_ok/nway_restart, eth_*). the e1000e list already carries net/ethernet
# and the flow dissector.
CORELIB_usbnet := $(CORELIB_usbxhci) $(CORELIB_e1000e) drivers/net/mii.c
CRYPTOLIB_usbnet = $(CRYPTOLIB_COMMON)
# ahci: scsi/block core set + the async probe workqueue libata uses. libata's
# blacklist (ata_dev_blacklisted) matches the device model string with the
# real lib/glob.c, so that file is linked instead of a stub.
CORELIB_ahci := $(CORELIB_usb_storage) kernel/async.c lib/glob.c
# mt76 takes every rx buffer from a page pool (MT76_CORE selects PAGE_POOL), so the
# real net/core/page_pool.c is linked. CONFIG_PAGE_POOL comes from
# config/mt792x.config. A stubbed page_pool_create aborts, so no mt7921 or mt7925
# card comes up.
CORELIB_mt7921e := $(CORELIB_iwlwifi) net/core/page_pool.c
CORELIB_mt7925  := $(CORELIB_iwlwifi) net/core/page_pool.c
# ath11k/ath12k link the real QMI encode/decode helper: qmi.c references
# qmi_response_type_v01_ei as DATA, which gen_stubs refuses to fake, and the
# same file provides the encoders/decoders the driver calls. self-contained
# upstream source (846 lines, no device).
CORELIB_ath12k  := $(CORELIB_iwlwifi) drivers/soc/qcom/qmi_encdec.c
CORELIB_ath11k  := $(CORELIB_ath12k)
CORELIB_rtw89  := $(CORELIB_iwlwifi)
# hwsim shares the wifi core set: it is the same cfg80211 + mac80211 stack. its
# own file needs the rhashtable (the radio table) and a little more lib/ than
# the pci families, which CORELIB_iwlwifi already carries.
CORELIB_hwsim  := $(CORELIB_iwlwifi)
CORELIB_apitest := $(CORELIB_i2chid) lib/rhashtable.c lib/nlattr.c lib/scatterlist.c
# hidsim and tplogic have no crypto and no sg_* user, so they skip it.
CORELIB_hidsim  := $(CORELIB_i2chid) lib/rhashtable.c lib/nlattr.c \
                   kernel/irq/irq_sim.c
CORELIB_tplogic := $(CORELIB_i2chid) lib/rhashtable.c lib/nlattr.c
# hidparse (hid-core, hid-quirks and hid-debug on their own) needs these objects: lib/nlattr.c and
# lib/kobject.c (kobject_init, __nla_parse), and lib/kstrtox.c and lib/ctype.c for the real
# param_ops_ullong and param_ops_ushort bodies in lx_data.c. This is the smallest set that links. The
# input and hidraw entry points stay stubs, because those modules are not in the image.
CORELIB_hidparse := lib/nlattr.c lib/kstrtox.c lib/ctype.c lib/kobject.c \
                    lib/klist.c lib/kfifo.c lib/string_helpers.c \
                    kernel/notifier.c drivers/base/devres.c
# drm family: the unmodified upstream helpers the drm core and cirrus call.
# lib/string.c is deliberately NOT here (it defines strcpy/strcmp, which musl
# owns in this container); the few string helpers the drm core needs are
# hand-written in lx_drm_misc.c.
CORELIB_drmcirrus := lib/find_bit.c lib/bitmap.c lib/bsearch.c lib/sort.c \
                     lib/list_sort.c lib/llist.c lib/ctype.c \
                     lib/kstrtox.c lib/string_helpers.c lib/rbtree.c \
                     lib/scatterlist.c lib/xarray.c lib/idr.c lib/radix-tree.c \
                     lib/seq_buf.c fs/seq_file.c lib/kobject.c lib/klist.c \
                     lib/nlattr.c drivers/base/devres.c lib/devres.c \
                     drivers/base/component.c drivers/video/hdmi.c \
                     drivers/i2c/i2c-core-base.c
CORELIB_bochs := $(CORELIB_drmcirrus)
CORELIB_i915 := $(CORELIB_drmcirrus) lib/interval_tree.c drivers/i2c/algos/i2c-algo-bit.c
# maple tree: nouveau's uvmm region list.
CORELIB_nouveau := $(CORELIB_i915) lib/maple_tree.c drivers/i2c/i2c-core-smbus.c
# virtio_gpu: the drm core/helper set the other drm families link, plus the
# virtio-bus cores (ida/xarray/radix-tree for virtio_register_device, scatterlist
# for the rings) and the dma-buf/dma-resv object set the GEM PRIME path and
# sync_file export link.
CORELIB_virtio_gpu := $(CORELIB_drmcirrus) lib/scatterlist.c \
                      lib/interval_tree.c
# census core set census_all.sh measures a driver that has no family entry, using a generic upstream
# core set passed through KLD_CENSUS_CORE. Do not pass CORELIB_<name> on the command line: a
# command-line variable blocks every `CORELIB_$(driver) +=` below, because make ignores ordinary
# assignments to it.
ifneq ($(KLD_CENSUS_CORE),)
ifeq ($(CORELIB_$(driver)),)
CORELIB_$(driver) := $(KLD_CENSUS_CORE)
endif
endif
# families that link the upstream skb core (SKB_UPCORE_FAMILIES) get the core
# and its helpers in addition to their own list; CORE_SRCS is $(sort ...)ed,
# so a file listed twice is compiled once.
ifneq ($(filter $(driver),$(SKB_UPCORE_FAMILIES)),)
CORELIB_$(driver) += $(SKB_CORE_SRCS) $(SKB_CORE_LIBS)
endif
# same append pattern for the timer wheel; CORE_SRCS is $(sort)ed, so a file
# already present is compiled once.
ifneq ($(filter $(driver),$(TIMER_UPCORE_FAMILIES)),)
CORELIB_$(driver) += $(TIMER_CORE_SRCS)
endif
# and for the real workqueue; timer.c must also be linked (delayed work).
ifneq ($(filter $(driver),$(WQ_UPCORE_FAMILIES)),)
CORELIB_$(driver) += $(WQ_CORE_SRCS)
endif
# and for the real hrtimers (their ns sleepers reuse the timer wheel).
ifneq ($(filter $(driver),$(HRT_UPCORE_FAMILIES)),)
CORELIB_$(driver) += $(HRT_CORE_SRCS)
endif
# and for the real seq_file/d_path helpers (see SEQ_* above).
ifneq ($(filter $(driver),$(SEQ_UPCORE_FAMILIES)),)
CORELIB_$(driver) += $(SEQ_CORE_SRCS)
endif
# and for the real firmware loader (see FW_LOADER_* above).
ifneq ($(filter $(driver),$(FW_LOADER_FAMILIES)),)
CORELIB_$(driver) += $(FW_LOADER_SRCS)
endif

# WPA2 supplicant library: pure logic plus the six kernel-crypto bindings.
# linked into the families that install keys (apitest, iwlwifi).
WPA_apitest := wifi/wpa_psk.c wifi/wpa_psk_crypto_kernel.c
WPA_iwlwifi := wifi/wpa_psk.c wifi/wpa_psk_crypto_kernel.c
# the hwsim family's own test supplies the eapol/key ops for both ends of the
# 4-way handshake, so it links the supplicant library exactly as iwlwifi does.
WPA_hwsim := wifi/wpa_psk.c wifi/wpa_psk_crypto_kernel.c
WPA_mt7921e := $(WPA_iwlwifi)
WPA_mt7925 := $(WPA_iwlwifi)
WPA_ath11k := $(WPA_iwlwifi)
WPA_ath12k := $(WPA_iwlwifi)
WPA_rtw89 := $(WPA_iwlwifi)
WPA_SRCS := $(WPA_$(driver))

# CRYPTO LIBRARY: the unmodified kernel crypto API core, the generic ciphers
# and hashes it needs, and the templates mac80211 instantiates by name
# ("ccm(aes)", "gcm(aes)", "cmac(aes)", "hmac(sha1)", "hmac(sha256)",
# "ctr(aes)"). only the families that install keys link it.
CRYPTOLIB_COMMON := crypto/api.c crypto/algapi.c crypto/cipher.c crypto/aead.c \
                    crypto/shash.c crypto/ahash.c crypto/skcipher.c crypto/lskcipher.c \
                    crypto/scatterwalk.c crypto/algboss.c \
                    crypto/aes_generic.c crypto/ccm.c crypto/gcm.c \
                    crypto/ghash-generic.c crypto/ctr.c crypto/cbc.c \
                    crypto/cmac.c crypto/hmac.c crypto/sha1_generic.c \
                    crypto/sha256_generic.c crypto/crypto_null.c \
                    lib/crypto/aes.c lib/crypto/gf128mul.c lib/crypto/utils.c \
                    lib/crypto/memneq.c lib/crypto/arc4.c \
                    lib/crypto/sha1.c lib/crypto/sha256.c lib/ctype.c
CRYPTOLIB_iwlwifi := $(CRYPTOLIB_COMMON)
CRYPTOLIB_apitest := $(CRYPTOLIB_COMMON)
CRYPTOLIB_btusb := $(CRYPTOLIB_COMMON) crypto/kpp.c crypto/ecdh.c crypto/ecdh_helper.c crypto/ecc.c
# mt7921e/rtw89 reuse CORELIB_iwlwifi and the same mac80211/cfg80211, so they
# instantiate the exact same crypto templates iwlwifi does. without the core
# they carried 10-11 crypto abort stubs, so any WPA connect would have aborted
# the container; the provider set is identical to iwlwifi's, which links fine.
#
CRYPTOLIB_mt7921e := $(CRYPTOLIB_COMMON)
CRYPTOLIB_mt7925  := $(CRYPTOLIB_COMMON)
CRYPTOLIB_ath12k  := $(CRYPTOLIB_COMMON)
CRYPTOLIB_ath11k  := $(CRYPTOLIB_COMMON)
CRYPTOLIB_rtw89   := $(CRYPTOLIB_COMMON)
# hwsim runs the same mac80211 key paths (the WPA2 test installs CCMP keys), so
# it needs the same crypto templates.
CRYPTOLIB_hwsim   := $(CRYPTOLIB_COMMON)
CRYPTOLIB := $(CRYPTOLIB_$(driver))

# lx_misc.c's pm notifier chain needs the notifier core, which the drm families did not link.
ifneq ($(filter bochs drmcirrus i915 virtio_gpu nouveau kdrmtest,$(driver)),)
CORELIB_$(driver) += kernel/notifier.c
endif
CORE_SRCS := $(addprefix $(LINUX)/,$(sort $(CORES_ALL) $(CORES_$(driver)) $(CORELIB_$(driver)) $(CRYPTOLIB)))
CORE_OBJS := $(patsubst $(LINUX)/%.c,$(BUILD)/core/%.o,$(patsubst $(LINUX)/%.S,$(BUILD)/core/%.o,$(CORE_SRCS)))
# imported acpica objects are counted with the cores: their undefined symbols
# need providers too, and their definitions provide for the drivers.
CORE_OBJS += $(ACPICA_OBJS)

# Two kinds of shim source:
#   lx_emul/*.c        userspace code with no kernel headers: the container plumbing,
#                      the entry point, logging and the abort trap.
#   lx_emul/kimpl/*.c  kernel code, built with the driver's CFLAGS and Linux headers.
# The compiler checks every prototype there, so a shim with a wrong signature fails
# the build instead of corrupting data quietly.
comma := ,
EMUL_SRCS  := $(wildcard lx_emul/*.c)
# redzone=1: a debug build that names every write behind a heap buffer (lx_redzone.c).
ifneq ($(redzone),1)
EMUL_SRCS  := $(filter-out lx_emul/lx_redzone.c,$(EMUL_SRCS))
else
REDZONE_WRAP := $(patsubst %,-Wl$(comma)--wrap=%,malloc calloc free realloc posix_memalign malloc_usable_size kfree __kmalloc_noprof __kmalloc_node_noprof __kmalloc_node_track_caller_noprof __kmalloc_large_noprof __kmalloc_cache_noprof kmem_cache_alloc_noprof lx_broker_call)
endif
EMUL_OBJS  := $(patsubst lx_emul/%.c,$(BUILD)/emul/%.o,$(EMUL_SRCS))
KIMPL_SRCS := $(wildcard lx_emul/kimpl/*.c)
# the crypto binding only exists for the families that link CRYPTOLIB; the
# other containers must not grow its references.
ifeq ($(CRYPTOLIB),)
KIMPL_SRCS := $(filter-out $(wildcard lx_emul/kimpl/lx_crypto*.c),$(KIMPL_SRCS))
endif
# the acpica binding only exists for the families that link ACPICA; the other
# containers must not grow its references.
ifeq ($(filter $(driver),$(ACPICA_FAMILIES)),)
KIMPL_SRCS := $(filter-out $(wildcard lx_emul/kimpl/lx_acpi*.c),$(KIMPL_SRCS))
endif
# the drm shim (lx_drm_*) is family-specific: other containers must not grow
# its references or its parse helpers.
ifneq ($(filter $(driver),drmcirrus bochs i915 virtio_gpu nouveau kdrmtest),$(driver))
KIMPL_SRCS := $(filter-out $(wildcard lx_emul/kimpl/lx_drm_*.c),$(KIMPL_SRCS))
endif
# the usb shim (lx_usb.c) is family-specific: it answers usbcore/xhci's ACPI,
# IOMMU and debugfs hooks, and component_add() must not collide with the drm
# families' real drivers/base/component.c.
USB_FAMILIES := usbxhci btusb usb_storage usbnet sndusb usbserial uvc
ifneq ($(filter $(driver),$(USB_FAMILIES)),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_usb.c,$(KIMPL_SRCS))
endif
# the usb bridge hcd (lx_usbbridge.c) belongs to btusb and uvc.
ifneq ($(filter $(driver),btusb uvc),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_usbbridge.c,$(KIMPL_SRCS))
endif
# the bluetooth manager files belong only to the bluetooth family.
ifneq ($(driver),btusb)
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_btcore.c lx_emul/kimpl/lx_btmgr.c lx_emul/kimpl/lx_bthogp.c lx_emul/kimpl/lx_btkeys.c,$(KIMPL_SRCS))
endif
# the v4l2 shim serves the uvc container's camera nodes.
ifneq ($(driver),uvc)
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_v4l2.c,$(KIMPL_SRCS))
endif
# the families that compile the real regmap core must not link the hand
# subset: same symbols, different (weaker) semantics.
ifneq ($(filter $(driver),$(REGMAP_FAMILIES)),)
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_regmap.c,$(KIMPL_SRCS))
endif
# the skb bottom layer (page frag, data providers) belongs only to the
# families that link the upstream skb core.
ifneq ($(filter $(driver),$(SKB_UPCORE_FAMILIES)),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_skb_base.c,$(KIMPL_SRCS))
endif
# the timer-wheel bottom layer (softirq, tick thread, one-cpu tmigr) defines
# lx_timers_start and needs timer.c, so only the TIMER_UPCORE_FAMILIES link it;
# the others keep lx_work.c's hand timer.
ifneq ($(filter $(driver),$(TIMER_UPCORE_FAMILIES)),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_timerup.c,$(KIMPL_SRCS))
endif
# the workqueue bottom layer (topology data, scheduler hooks, lx_wq_start)
# belongs only to the families that link kernel/workqueue.c.
ifneq ($(filter $(driver),$(WQ_UPCORE_FAMILIES)),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_wqbase.c,$(KIMPL_SRCS))
endif
# the real hrtimer core replaces the hand lx_hrtimer.c for the families that
# link kernel/time/hrtimer.c; the hrtimer bottom layer (tick/clock-event
# answers, retrigger fan-out) is lx_hrtimerup.c.
ifneq ($(filter $(driver),$(HRT_UPCORE_FAMILIES)),)
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_hrtimer.c,$(KIMPL_SRCS))
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_hrtimerup.c,$(KIMPL_SRCS))
endif
# the seq_file bottom layer (iov_iter copy, num_to_str, names_cachep, the dcache
# seqlocks) belongs only to the families that link fs/seq_file.c + fs/d_path.c.
# SEQ_BOTTOM_FAMILIES lets the census link the bottom layer for a row whose
# CORELIB already carries fs/seq_file.c (its generic core set) without pulling
# in SEQ_CORE_SRCS through the append below. Empty for every real family.
#
ifneq ($(filter $(driver),$(SEQ_UPCORE_FAMILIES) $(SEQ_BOTTOM_FAMILIES)),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_seqbase.c,$(KIMPL_SRCS))
endif
# the hand firmware shim and the real loader define the same symbols: keep
# exactly one per family. the bottom layer (lx_fwbase.c) belongs only to the
# loader families.
ifneq ($(filter $(driver),$(FW_LOADER_FAMILIES)),)
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_firmware.c,$(KIMPL_SRCS))
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_fwbase.c,$(KIMPL_SRCS))
endif
# the shim block_device (lx_bdev.c) provides bdev_alloc/bdev_drop/bdi_alloc for
# the block core's gendisk half; it belongs only to the families that link
# block/genhd.c, and no other container may grow those references. virtio_blk
# links the very same BLOCKCORE_SRCS (genhd.c calls bdev_alloc in
# __alloc_disk_node), so it must carry the shim too: without it those symbols
# fall through to the aborting generated stubs and the OLD host load only
# "passed" because no PCI device bound - virtblk_probe -> blk_mq_alloc_disk
# would abort the moment QEMU attached a -device virtio-blk-pci.
BLOCK_FAMILIES := blocktest virtio_blk usb_storage ahci
ifneq ($(filter $(driver),$(BLOCK_FAMILIES)),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_bdev.c,$(KIMPL_SRCS))
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_disk.c,$(KIMPL_SRCS))
endif
# apitest must stay out of SEQ_UPCORE_FAMILIES. It links lx_crypto_shim.c, which defines a stand-in
# seq_printf for crypto's /proc output, and fs/seq_file.c defines the real one. Having both is a link
# error on purpose. The i915 family has its own mmio seam with the register model
# (kld/drm/i915_model.c, which logs the calling driver function).
ifneq ($(filter $(driver),i915),)
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_mmio_sim.c,$(KIMPL_SRCS))
endif
# the hd-audio bottom layer (legacy dsp answer + companion-amp decline)
# belongs only to the sndhda family.
ifneq ($(filter $(driver),sndhda),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_sndbase.c,$(KIMPL_SRCS))
endif
# the software-only input_dev behind CONFIG_SND_JACK_INPUT_DEV is needed by
# every family that links the ALSA core.
ifneq ($(filter $(driver),sndhda sndusb),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_jack.c,$(KIMPL_SRCS))
endif
# the PCM bridge drives a real ALSA substream with snd_pcm_kernel_write, so it links
# only where the ALSA core does: sndhda, and the usb-audio family that reuses the same
# PCM source. Every other container must not carry its reference.
ifneq ($(filter $(driver),sndhda sndusb),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_audio.c,$(KIMPL_SRCS))
endif
# the usb HID keyboard bridge wraps hid_safe_input_report and forwards keyboard reports
# to the kernel. Only the usbxhci family owns a usbhid to wrap. Its --wrap flag is set
# in LDWRAP_usbxhci below.
ifneq ($(filter $(driver),usbxhci),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_usbhid.c,$(KIMPL_SRCS))
endif
# the usb HID tablet bridge (absolute pointer) wraps input_event and forwards the
# hid-input-decoded ABS_X, ABS_Y and BTN_* sample to the kernel. Only usbxhci owns a
# usb-tablet. Its --wrap flag is set in LDWRAP_usbxhci below.
ifneq ($(filter $(driver),usbxhci),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_usbtablet.c,$(KIMPL_SRCS))
endif
# the usb-serial receive check wraps the TTY core's __tty_insert_flip_string_flags to
# capture what ftdi_sio receives. Only the usbserial family asks for it. Its --wrap
# flag is set in LDWRAP_usbserial.
ifneq ($(filter $(driver),usbserial),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_usbserial.c,$(KIMPL_SRCS))
endif
# the TTY core's foreign references (splice/sysctl/proc_tty hooks, capable(),
# and the n_tty_init()+tty_init() start-up a real kernel gets from printk and
# drivers/char/mem.c). only the usbserial family links the TTY core, and the
# file references its symbols directly.
ifneq ($(filter $(driver),usbserial),)
else
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_tty_deps.c,$(KIMPL_SRCS))
endif
# the network structs in later kernels differ, and a gpu needs none of them.
ifneq ($(filter nouveau,$(driver)),)
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_net.c lx_emul/kimpl/lx_netdev.c lx_emul/kimpl/lx_xdp.c lx_emul/kimpl/lx_gro.c lx_emul/kimpl/lx_genl.c,$(KIMPL_SRCS))
endif
# the touchpad bridge belongs to the i2c touchpad families only
ifeq ($(filter $(driver),i2chid i2chidsim hidsim),)
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_tp_bridge.c,$(KIMPL_SRCS))
endif
# /dev/videoN (lx_v4l2.c) needs the v4l2 core, which only the camera family links.
ifneq ($(driver),uvc)
KIMPL_SRCS := $(filter-out lx_emul/kimpl/lx_v4l2.c,$(KIMPL_SRCS))
endif
KIMPL_OBJS := $(patsubst lx_emul/kimpl/%.c,$(BUILD)/emul/kimpl_%.o,$(KIMPL_SRCS))
EMUL_OBJS  += $(KIMPL_OBJS)
# a test harness is kernel-context code too (checked prototypes).
TEST_SRCS  := $(TEST_$(driver))
TEST_OBJS  := $(patsubst tests/%.c,$(BUILD)/emul/test_%.o,$(patsubst drm/%.c,$(BUILD)/emul/tdrm_%.o,$(TEST_SRCS)))
EMUL_OBJS  += $(TEST_OBJS)
WPA_OBJS   := $(patsubst wifi/%.c,$(BUILD)/emul/wifi_%.o,$(WPA_SRCS))
EMUL_OBJS  += $(WPA_OBJS)
# the poll-only power translator lives with the ACPICA families.
ifneq ($(filter $(driver),$(ACPICA_FAMILIES)),)
KPOWER_OBJ := $(BUILD)/power/kpower.o
EMUL_OBJS  += $(KPOWER_OBJ)
$(KPOWER_OBJ): power/kpower.c power/kpower.h
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) $(FAMCFLAGS) -I$(CURDIR) -c -o $@ $<
endif
TP_LOGIC_OBJ := $(BUILD)/input/tp_logic.o
EMUL_OBJS  += $(TP_LOGIC_OBJ)
$(TP_LOGIC_OBJ): input/tp_logic.c
	@mkdir -p $(dir $@)
	$(MUSLCC) $(EMUL_CFLAGS) -I$(CURDIR) -c -o $@ $<
# the generated ACPI table blob belongs to the SIMULATED family only: the real
# i2chid family reads the firmware tables through the kernel broker.
ifeq ($(driver),i2chidsim)
EMUL_OBJS  += $(ACPICA_BLOB_OBJ)
endif
# in-container drm client (kernel context) is family code, not a test.
DRMCLIENT_SRCS := $(DRMCLIENT_$(driver))
DRMCLIENT_OBJS := $(patsubst drm/%.c,$(BUILD)/emul/drm_%.o,$(DRMCLIENT_SRCS))
EMUL_OBJS  += $(DRMCLIENT_OBJS)
APPTEST_OBJS := $(patsubst tests/%.c,$(BUILD)/emul/app_%.o,$(APPTEST_$(driver)))
EMUL_OBJS  += $(APPTEST_OBJS)

# include order matters, so copy Kbuild's exactly
# This is LINUXINCLUDE + USERINCLUDE from the upstream Makefile, verbatim in
# order. Getting this wrong produces "asm/types.h not found" and similar, because
# the arch's generated/ wrapper dirs must precede the generic ones. Our own
# shim-include comes FIRST so a hand-written override can win.
INCS := -Ilx_emul \
        -Ilx_emul/shim-include \
        -I$(KGEN)/arch/x86/include/generated \
        -I$(LINUX)/arch/x86/include \
        -I$(KGEN)/include \
        -I$(LINUX)/include \
        -I$(LINUX)/arch/x86/include/uapi \
        -I$(KGEN)/arch/x86/include/generated/uapi \
        -I$(LINUX)/include/uapi \
        -I$(KGEN)/include/generated/uapi \
        -I$(DRVDIR)

# -DMODULE is needed here. upstream's module_init() then expands to an init_module()
# alias of the driver's init function, which is the entry point the container calls.
# No macro changes are needed.
KDEFS := -D__KERNEL__ -DMODULE -DKBUILD_MODNAME='"$(driver)"' \
         -DCONFIG_X86_64 -DCONFIG_64BIT

# freestanding-ish: kernel code must not pull musl's headers for things it
# defines itself. -fno-strict-aliasing matches the kernel's own build.
# Kbuild force-includes kconfig.h into every kernel TU; it pulls in
# generated/autoconf.h. Matching that exactly means the driver sees the same
# CONFIG_* view it would in-tree.
CFLAGS := -std=gnu11 -O2 -g -fno-strict-aliasing -fno-common \
          -ffreestanding -fno-stack-protector \
          -include $(LINUX)/include/linux/kconfig.h \
          -include $(LINUX)/include/linux/compiler_types.h \
          -include $(CURDIR)/lx_emul/kimpl/lx_undef.h \
          -Wno-unused -Wno-implicit-function-declaration -Werror=return-type \
          -Wno-builtin-declaration-mismatch -Wno-incompatible-pointer-types \
          -Wno-int-conversion -Wno-discarded-qualifiers \
          $(KDEFS) $(INCS)

# per-family flags mirroring the upstream makefiles: iwlwifi adds -I$(src) for
# its own headers and mvm adds -I$(src)/../; mac80211 is built with -DDEBUG.
FAMCFLAGS_iwlwifi := -I$(LINUX)/drivers/net/wireless/intel/iwlwifi \
                     -I$(LINUX)/drivers/net/wireless/intel/iwlwifi/mvm
FAMCFLAGS := $(FAMCFLAGS_$(driver))
# compile the hand skb half out of lx_net.c where the upstream skb core is
# linked (both define the same symbols).
ifneq ($(filter $(driver),$(SKB_UPCORE_FAMILIES)),)
FAMCFLAGS += -DKLD_SKB_UPSTREAM
# btusb links net/core/sock.c itself
ifeq ($(driver),btusb)
FAMCFLAGS += -DKLD_REAL_SOCK
endif
endif
# the real timer wheel owns the timer_list/msleep/schedule_timeout symbols in
# these families; the shim's hand halves compile themselves out.
ifneq ($(filter $(driver),$(TIMER_UPCORE_FAMILIES)),)
FAMCFLAGS += -DKLD_TIMER_UPSTREAM
endif
# the real workqueue owns schedule_work/queue_delayed_work/flush/cancel and the
# system_wq pointers in these families; the hand half compiles out.
ifneq ($(filter $(driver),$(WQ_UPCORE_FAMILIES)),)
FAMCFLAGS += -DKLD_WQ_UPSTREAM
endif
# the real hrtimer core owns hrtimer_init/start/cancel/forward in these
# families; the hand lx_hrtimer.c is filtered out.
ifneq ($(filter $(driver),$(HRT_UPCORE_FAMILIES)),)
FAMCFLAGS += -DKLD_HRT_UPSTREAM
endif
# the families that link lib/hexdump.c (the SEQ core) get hex_to_bin/hex2bin/
# bin2hex/hex_dump_to_buffer from upstream; the hand copy in lx_libhex.c
# compiles itself out.
ifneq ($(filter $(driver),$(SEQ_UPCORE_FAMILIES)),)
FAMCFLAGS += -DKLD_HEX_UPCORE
endif

# aggregate-session counter in tests/wifi_ctl.c.
LDWRAP_iwlwifi := -Wl,--wrap=ieee80211_start_tx_ba_session -Wl,--wrap=ieee80211_stop_rx_ba_session -Wl,--wrap=ieee80211_restart_hw
# wifi_ctl.c (linked by hwsim too) defines the two wrappers.
LDWRAP_hwsim := $(LDWRAP_iwlwifi)
LDWRAP_mt7921e := $(LDWRAP_iwlwifi)
LDWRAP_mt7925 := $(LDWRAP_iwlwifi)
LDWRAP_ath11k := $(LDWRAP_iwlwifi)
LDWRAP_ath12k := $(LDWRAP_iwlwifi)
LDWRAP_rtw89 := $(LDWRAP_iwlwifi)
# the usb HID keyboard bridge wraps the usbhid report entry so it can forward a
# decoded keyboard report to the kernel without touching upstream. usbxhci is
# the only family with a usbhid.
# render only: see drm/i915_share.c
LDWRAP_i915 := -Wl,--wrap=i915_gem_gtt_prepare_pages -Wl,--wrap=intel_vgt_balloon -Wl,--wrap=intel_vgt_deballoon -Wl,--wrap=i915_gem_stolen_lmem_setup
LDWRAP_usbxhci := -Wl,--wrap=hid_safe_input_report -Wl,--wrap=input_event
# the usb-serial receive proof wraps the TTY core's insert so the family's test
# can see the bytes ftdi_sio received without touching the driver.
LDWRAP_usbserial := -Wl,--wrap=__tty_insert_flip_string_flags
# the container itself is ordinary userspace code.
EMUL_CFLAGS := -std=gnu11 -O2 -g -Wall -Ilx_emul \
               -DKLD_DRIVER_NAME='"$(driver)"' \
               -DKLD_KERNEL_VERSION='"$(KVER)"'

CONTAINER := $(BUILD)/kld-$(driver).elf

# generated kernel match table
# every built family's container is run on the HOST with --kld-ids, which
# prints the pci id table the driver itself registered; the result is written
# to build/kld_match_table.cpp for the kernel to embed. families without a
# kld/families/<family>.manifest are test containers and are ignored. not
# checked in.
.PHONY: match-table
match-table: $(CONTAINER)
	@bash tools/gen_match_table.sh $(abspath build)
all: match-table

.PHONY: all census clean check-tree
.DEFAULT_GOAL := all
all: $(CONTAINER)

check-tree:
	@test -d $(LINUX)/include/linux || { \
	  echo "KLD: vendored tree missing: $(LINUX)"; \
	  echo "KLD: run tools/fetch_linux.sh $(KVER)"; exit 1; }
	@test -d $(DRVDIR) || { echo "KLD: driver sources missing: $(DRVDIR)"; exit 1; }

$(BUILD)/emul/app_%.o: tests/%.c
	@mkdir -p $(dir $@)
	$(MUSLCC) $(EMUL_CFLAGS) -c -o $@ $<

$(BUILD)/emul/test_%.o: tests/%.c
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) $(FAMCFLAGS) -I$(CURDIR) -c -o $@ $<

# family drm files that include the driver's own headers (i915 render only).
$(BUILD)/emul/tdrm_%.o: drm/%.c
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) $(FAMCFLAGS) -I$(CURDIR) -c -o $@ $<

MODNAME_OF = $(subst -,_,$(basename $(notdir $(1))))
# the init-module ALIAS is normally the file's basename, but two different
# modules in one container can share one: drivers/hid/hid-core.c (module "hid")
# and drivers/hid/usbhid/hid-core.c (module "usbhid") both declare hid_init().
# kbuild names a module by its obj-$(CONFIG) name, not by a source basename, so
# the usbhid one gets the alias "usbhid" here. every other file keeps its
# basename (tests call those aliases by name). KBUILD_BASENAME stays the true
# basename. the usb_storage family adds a second case: drivers/usb/storage/usb.c
# (module "usb-storage") shares the basename "usb" with drivers/usb/core/usb.c
# (module "usb"), so the storage one gets "usb_storage".
#
INITNAME_OF = $(if $(filter drivers/hid/usbhid/hid-core.c,$(patsubst $(LINUX)/%,%,$(1))),usbhid,$(if $(filter drivers/usb/storage/usb.c,$(patsubst $(LINUX)/%,%,$(1))),usb_storage,$(call MODNAME_OF,$(1))))
# Core files that are BUILT-IN in the pinned config (CONFIG_NVMEM=y, CONFIG_NET=y):
# compiled without -DMODULE, so their initcall lands in its .initcallN section
# (lx_corelib_init runs every level) and no init_module alias is created. With
# -DMODULE the nvmem core's alias would be kld_init_core, which collides with
# net/wireless/core.c in the wifi families; flow_dissector's core_initcall would
# become a kld_init_flow_dissector alias that nothing ever calls, leaving
# flow_keys_dissector's offsets zeroed. The rule below is the only user.
CORE_BUILTIN_SRCS := drivers/nvmem/core.c net/core/flow_dissector.c net/core/sock.c \
                     $(TTYCORE_SRCS)
# iwlwifi's pcie/drv.c declares iwl_dev_info_table (the device -> full cfg
# mapping the probe uses) as static unless CONFIG_IWLWIFI_KUNIT_TESTS is set.
# --kld-fw needs that table to resolve the cards whose id entry carries only a
# trans cfg, so this ONE object is compiled with the kunit visibility switch.
# the source is untouched and no other translation unit sees the macro.
#
IWL_KUNIT_VIS = $(if $(filter drivers/net/wireless/intel/iwlwifi/pcie/drv.c,$(patsubst $(LINUX)/%,%,$<)),-DCONFIG_IWLWIFI_KUNIT_TESTS=1)
# dma_fence_default_wait stores `current` in its stack callback and
# dma_fence_signal wake_up_process()es it from whichever thread signals the
# fence. With the shared pcpu_hot dummy that wake reaches no task, so a blocking
# dma-fence wait (VIRTGPU_WAIT, SYNCOBJ_WAIT, i915 waits) sleeps to its full
# timeout even though the fence signaled. This ONE object therefore sees the
# per-thread current shim, exactly like kernel/time/timer.c.
# drm_syncobj.c too: every vulkan fence wait that began before the gpu was done slept to its timeout.
# i915_request.c has the same wait.tsk = current; wake_up_process pattern.
DMAFENCE_CURRENT = $(if $(filter drivers/dma-buf/dma-fence.c drivers/gpu/drm/drm_syncobj.c drivers/gpu/drm/i915/i915_request.c lib/klist.c,$(patsubst $(LINUX)/%,%,$<)),-I$(CURDIR)/lx_emul/shim-timer)

$(BUILD)/driver/%.o: $(DRVDIR)/%.c | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) $(DMAFENCE_CURRENT) $(if $(filter $(patsubst $(LINUX)/%,%,$<),$(BUILTIN_$(driver))),$(filter-out -DMODULE,$(CFLAGS)),$(CFLAGS)) $(IWL_KUNIT_VIS) -I$(dir $<) $(FAMCFLAGS) \
	  $(if $(filter net/mac80211/%,$(patsubst $(LINUX)/%,%,$<)),-DDEBUG) \
	  $(if $(filter usbnet,$(driver)),-DKBUILD_MODNAME='"$(call MODNAME_OF,$<)"') \
	  $(if $(filter usbnet,$(driver)),-D__mod_usb__products_device_table=__kld_mod_usb_$(call MODNAME_OF,$<)_device_table) \
	  -DKBUILD_BASENAME='"$(call MODNAME_OF,$<)"' -DKBUILD_MODFILE='"$(basename $(patsubst $(LINUX)/%,%,$<))"' \
	  $(if $(MULTI_$(driver)),-Dinit_module=kld_init_$(call INITNAME_OF,$<) -Dcleanup_module=kld_exit_$(call INITNAME_OF,$<)) -c -o $@ $<
	@# dma-buf's subsys_initcall function is static and nothing runs initcall sections here: export the symbol of the
	@# compiled object (upstream source untouched) so the drm container can run it once.
	@$(if $(filter drivers/dma-buf/dma-buf.c,$(patsubst $(LINUX)/%,%,$<)),objcopy --globalize-symbol=dma_buf_init $@)

# regmap compiles with CONFIG_DEBUG_FS undefined: the container has no debugfs
# and internal.h then removes the seq_file/debugfs dependency.
$(BUILD)/core/drivers/base/regmap/%.o: $(LINUX)/drivers/base/regmap/%.c | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) $(FAMCFLAGS) -I$(LINUX)/drivers/base/regmap \
	  -include $(CURDIR)/lx_emul/kimpl/lx_undef_regmap.h \
	  -Dinit_module=kld_init_$(call INITNAME_OF,$<) \
	  -Dcleanup_module=kld_exit_$(call INITNAME_OF,$<) \
	  -c -o $@ $<

# timer.c is obj-y upstream: built WITHOUT -DMODULE so device_initcall/core
# initcall macros exist. two container-only build choices:
#   -I shim-timer   current -> the calling thread's task (schedule_timeout
#                   stores `current` in its on-stack timer and must be woken);
#   -include lx_undef_timer.h  no CONFIG_SYSCTL (no /proc in the container).
#
$(BUILD)/core/kernel/time/timer.o: $(LINUX)/kernel/time/timer.c | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) -I$(CURDIR)/lx_emul/shim-timer $(filter-out -DMODULE,$(CFLAGS)) \
	  $(FAMCFLAGS) -include $(CURDIR)/lx_emul/kimpl/lx_undef_timer.h \
	  -c -o $@ $<

# workqueue.c is obj-y upstream too: __setup/__init stages only exist without
# -DMODULE. it also uses current for real (worker threads carry PF_WQ_WORKER and
# their own state), so it sees the per-thread current shim; CONFIG_SYSFS is off
# because the container has no sysfs (lx_undef_wq.h).
$(BUILD)/core/kernel/workqueue.o: $(LINUX)/kernel/workqueue.c | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) -I$(CURDIR)/lx_emul/shim-timer $(filter-out -DMODULE,$(CFLAGS)) \
	  $(FAMCFLAGS) -include $(CURDIR)/lx_emul/kimpl/lx_undef_wq.h \
	  -c -o $@ $<

# hrtimer.c is obj-y upstream (__init entry points exist only without -DMODULE)
# and uses current for real in the sleeper path (sl->task = current), so it sees
# the per-thread current shim. lx_undef_hrtimer.h builds it in the LOW-RES view:
# the container has no clock-event device, so there is no high-res mode and no
# oneshot tick to program - the periodic tick thread expires the queues.
$(BUILD)/core/kernel/time/hrtimer.o: $(LINUX)/kernel/time/hrtimer.c | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) -I$(CURDIR)/lx_emul/shim-timer $(filter-out -DMODULE,$(CFLAGS)) \
	  $(FAMCFLAGS) -include $(CURDIR)/lx_emul/kimpl/lx_undef_hrtimer.h \
	  -c -o $@ $<

# firmware_loader/main.c is obj-y (fs_initcall(firmware_class_init) exists only
# without -DMODULE) and includes "../firmware.h" from its own directory. the
# container-only view is lx_undef_fw.h: no FW_CACHE/PM/reboot/syscore machinery
# (there is no suspend in a container), no decompressors (files are served raw).
#
$(BUILD)/core/drivers/base/firmware_loader/main.o: $(LINUX)/drivers/base/firmware_loader/main.c | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) $(filter-out -DMODULE,$(CFLAGS)) $(FAMCFLAGS) \
	  -I$(LINUX)/drivers/base/firmware_loader \
	  -include $(CURDIR)/lx_emul/kimpl/lx_undef_fw.h \
	  -DKBUILD_BASENAME='"main"' \
	  -DKBUILD_MODFILE='"drivers/base/firmware_loader/main"' \
	  -c -o $@ $<

# mac80211_hwsim.c is compiled with CONFIG_VIRTIO undefined: the container has
# no virtio bus, so hwsim's optional virtio transport (and the
# register_virtio_driver() it would call) compiles out; frames go radio to radio
# in memory, the upstream perfect-medium path.
$(BUILD)/driver/drivers/net/wireless/virtual/mac80211_hwsim.o: $(LINUX)/drivers/net/wireless/virtual/mac80211_hwsim.c | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) $(FAMCFLAGS) -I$(dir $<) \
	  -include $(CURDIR)/lx_emul/kimpl/lx_undef_hwsim.h \
	  -DKBUILD_BASENAME='"mac80211_hwsim"' \
	  -DKBUILD_MODFILE='"drivers/net/wireless/virtual/mac80211_hwsim"' \
	  $(if $(MULTI_$(driver)),-Dinit_module=kld_init_$(call INITNAME_OF,$<) -Dcleanup_module=kld_exit_$(call INITNAME_OF,$<)) -c -o $@ $<

# lib/hexdump.c collides on exactly three symbols the shim owns deliberately:
# hex_asc/hex_asc_upper (lx_data.c's plain tables) and print_hex_dump
# (lx_misc.c's logger, which knows how to emit through the container log).
# renaming those three inside
# THIS translation unit keeps them working and lets the rest of the file become
# real - hex_dump_to_buffer is what fs/seq_file.c's seq_hex_dump() needs, and
# bin2hex/hex2bin/hex_to_bin/hex_asc_upper come along as upstream's own code.
#
SEQ_HEXDUMP_DEFS := -Dhex_asc=kld_hexdump_hex_asc \
                    -Dhex_asc_upper=kld_hexdump_hex_asc_upper \
                    -Dprint_hex_dump=kld_hexdump_print_hex_dump
$(BUILD)/core/lib/hexdump.o: $(LINUX)/lib/hexdump.c | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) $(FAMCFLAGS) $(SEQ_HEXDUMP_DEFS) -c -o $@ $<

$(BUILD)/core/%.o: $(LINUX)/%.c | check-tree
	@mkdir -p $(dir $@)
	@# built-in cores (CORE_BUILTIN_SRCS) compile without -DMODULE, so a
	@# MODULE_LICENSE in them expands MODULE_FILE -> MODULE_INFO(file,
	@# KBUILD_MODFILE); kbuild always supplies it, so do the same here.
	$(MUSLCC) $(DMAFENCE_CURRENT) $(if $(filter $(patsubst $(LINUX)/%,%,$<),$(CORE_BUILTIN_SRCS)),$(filter-out -DMODULE,$(CFLAGS)) -DKBUILD_BASENAME='"$(call MODNAME_OF,$<)"' -DKBUILD_MODFILE='"$(basename $(patsubst $(LINUX)/%,%,$<))"',$(CFLAGS)) $(FAMCFLAGS) \
	  $(if $(filter $(patsubst $(LINUX)/%,%,$<),$(CORE_BUILTIN_SRCS)),,-Dinit_module=kld_init_$(call INITNAME_OF,$<) -Dcleanup_module=kld_exit_$(call INITNAME_OF,$<)) \
	  -c -o $@ $<

# upstream assembly cores (arch/x86/lib/hweight.S) are assembled unmodified.
$(BUILD)/core/%.o: $(LINUX)/%.S | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) -D__ASSEMBLY__ -c -o $@ $<

# acpica in kernel context: upstream's own ccflags and its private headers,
# otherwise exactly the family's kernel CFLAGS and KGEN headers.
$(BUILD)/core/acpica/%.o: $(LINUX)/drivers/acpi/acpica/%.c | check-tree
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) -D_LINUX -DBUILDING_ACPICA -I$(LINUX)/drivers/acpi/acpica \
	  -Wno-stringop-truncation -c -o $@ $<

# the driver interface stamp (kos swap), the same hash the kernel is built with
$(BUILD)/emul/lx_main.o: EMUL_CFLAGS += -DKURONO_KLD_ABI=\"$(shell sh ../tools/swap/abi_id.sh kld)\"

$(BUILD)/emul/%.o: lx_emul/%.c
	@mkdir -p $(dir $@)
	$(MUSLCC) $(EMUL_CFLAGS) -c -o $@ $<

# the wpa library is kernel-context code (checked prototypes), but it is
# independent of any driver family.
$(BUILD)/emul/wifi_%.o: wifi/%.c
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) -c -o $@ $<

# drm client: kernel-context, includes the family headers by kld-relative path.
# DRMCFLAGS_<family> adds the family's own include paths to its drm client files.
$(BUILD)/emul/drm_%.o: drm/%.c
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) $(filter -DKLD_LX618,$(FAMCFLAGS)) $(DRMCFLAGS_$(driver)) -I$(CURDIR) -c -o $@ $<

# e1000e, rtl8139, e1000, igb and virtio_net do not link lib/kobject.c, so their
# lx_device keeps the local kobject_init/kobject_set_name_vargs; the other
# families use upstream. (r8169, also census-only before, links the cores the
# same way the built families do.)
KOBJECT_DEFS := $(if $(filter e1000e rtl8139 e1000 igb igc virtio_net r8169 pcnet32 ne2k_pci vmxnet3 tg3 atlantic alx,$(driver)),-DKLD_KOBJECT_LOCAL)

# the ACPICA families replace the pre-ACPI fake bindings in lx_misc/lx_bus.
KIMPL_ACPI_DEFS := $(if $(filter $(driver),$(ACPICA_FAMILIES)),-DKLD_ACPI_BUILD,)

# kernel-context shim: same flags as the driver, so prototypes are checked.
$(BUILD)/emul/kimpl_%.o: lx_emul/kimpl/%.c
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) $(FAMCFLAGS) -I$(LINUX) $(KIMPL_ACPI_DEFS) $(KOBJECT_DEFS) \
	  $(if $(filter drmcirrus bochs i915 virtio_gpu nouveau kdrmtest,$(driver)),-DKLD_DRM_OWNS_MODULE_OPS -DKLD_DRM_OWNS_CHRDEV,) \
	  $(if $(filter bochs,$(driver)),-DKLD_PAGE_CENSUS,) -c -o $@ $<

# the acpica binding: aclinux.h selects the kernel branch from __KERNEL__ plus
# these defines, and the namespace internals live next to the acpica objects.
$(BUILD)/emul/kimpl_lx_acpi_%.o: lx_emul/kimpl/lx_acpi_%.c
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) -I$(LINUX) -D_LINUX -DBUILDING_ACPICA \
	  -I$(LINUX)/drivers/acpi/acpica $(KOBJECT_DEFS) -c -o $@ $<

# the laptop table blob: generated, ignored, and only in the ACPICA families.
$(ACPICA_BLOB_SRC): tools/gen_acpi_blob.py
	@mkdir -p $(dir $@)
	@python3 -I tools/gen_acpi_blob.py --tables "$(ACPI_TABLES)" --out "$@" || \
	  { echo "KLD: ACPI tables missing: set ACPI_TABLES=<capture dir> and rebuild" >&2; \
	    rm -f "$@"; exit 1; }

$(ACPICA_BLOB_OBJ): $(ACPICA_BLOB_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) $(CFLAGS) -c -o $@ $<

# generated stubs depend on both halves being compiled: we can only know what
# is missing once we can see what the driver needs and what we provide.
# the exact lists also go to the tools: their build-dir globs would keep
# counting an object that a core-list change dropped (phantom stubs).
KLD_OBJ_LISTS = KLD_DRV_OBJS='$(DRV_OBJS)' KLD_CORE_OBJS='$(CORE_OBJS)' KLD_EMUL_OBJS='$(EMUL_OBJS)'
$(BUILD)/lx_stubs_gen.c: $(DRV_OBJS) $(CORE_OBJS) $(EMUL_OBJS)
	@mkdir -p $(dir $@)
	# no family is lenient: the drm families get their data and address-taken providers
	# from lx_drm_addrfn.c and lx_drm_kapi.c.
	$(KLD_OBJ_LISTS) bash tools/gen_stubs.sh $(BUILD) $@

$(BUILD)/emul/lx_stubs_gen.o: $(BUILD)/lx_stubs_gen.c
	$(MUSLCC) $(EMUL_CFLAGS) -c -o $@ $<

$(CONTAINER): $(DRV_OBJS) $(CORE_OBJS) $(EMUL_OBJS) $(BUILD)/emul/lx_stubs_gen.o
	$(MUSLCC) -static -no-pie -pthread $(LDWRAP_$(driver)) $(REDZONE_WRAP) -Wl,-T,$(CURDIR)/lx_emul/lx_initcalls.ld -o $@ $^
	@echo "KLD: built $@"
	@$(KLD_OBJ_LISTS) bash tools/symcensus.sh $(BUILD)
	@cp $(KGEN)/config.sha256 $(BUILD)/config.sha256

census: $(DRV_OBJS) $(CORE_OBJS) $(EMUL_OBJS)
	@$(KLD_OBJ_LISTS) bash tools/gen_stubs.sh $(BUILD) $(BUILD)/lx_stubs_gen.c >/dev/null
	@$(KLD_OBJ_LISTS) bash tools/symcensus.sh $(BUILD)

clean:
	rm -rf build
