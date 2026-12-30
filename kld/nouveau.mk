# family 8: nouveau (nvidia gsp-only gpus: turing to blackwell). the reasons
# for this driver, this kernel version and the fallback are in NVIDIA.md.
#
# the only family that does not build from KLD_KERNEL_VERSION: 6.12.99 has no
# hopper/blackwell code at all, 6.18 (the next longterm series) has it. the
# second pinned tree is used by this family alone; every other family keeps
# 6.12.99. the shim (lx_emul/kimpl) is compiled against whichever tree the
# family names, version differences sit behind LINUX_VERSION_CODE.

ifeq ($(driver),nouveau)
NVSRC := drivers/gpu/drm/nouveau
NVCFG := $(KGEN)/include/generated/autoconf.h
# upstream's Kbuild includes nvif/ nvkm/ dispnv04/ dispnv50/; kbuild2mk follows
# the includes with -I, so no list is typed by hand.
NV_OBJS := $(foreach m,nvif nvkm nouveau,$(shell python3 -I tools/kbuild2mk.py -I $(LINUX)/$(NVSRC) $(LINUX)/$(NVSRC)/Kbuild $(m) $(NVCFG) CONFIG_X86=y))
NV_DISP_OBJS  := $(shell python3 -I tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/display/Makefile drm_display_helper $(NVCFG))
NV_SCHED_OBJS := $(shell python3 -I tools/kbuild2mk.py $(LINUX)/drivers/gpu/drm/scheduler/Makefile gpu-sched $(NVCFG))

DRVSRCS_nouveau := $(addprefix drivers/gpu/drm/,$(patsubst %.o,%.c,$(DRM_DRM_OBJS) $(DRM_KMS_OBJS) $(DRM_QUIRK_OBJS) $(DRM_TTM_HELPER_OBJS) drm_exec.o drm_gpuvm.o drm_client.o drm_client_event.o drm_client_modeset.o)) \
  $(addprefix drivers/gpu/drm/display/,$(patsubst %.o,%.c,$(NV_DISP_OBJS))) \
  $(addprefix drivers/gpu/drm/scheduler/,$(patsubst %.o,%.c,$(NV_SCHED_OBJS))) \
  $(addprefix drivers/gpu/drm/ttm/,$(patsubst %.o,%.c,$(DRM_TTM_OBJS))) \
  $(addprefix $(NVSRC)/,$(patsubst %.o,%.c,$(NV_OBJS))) \
  $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS)))
BUILTIN_nouveau := $(addprefix drivers/dma-buf/,$(patsubst %.o,%.c,$(DMABUF_OBJS)))
MULTI_nouveau := 1
TEST_nouveau := tests/nouveau_init.c
DRMCLIENT_nouveau := drm/kdrm_client.c drm/kdrm_uapi.c drm/kdrm_render.c drm/kdrm_fence.c drm/nouveau_mmap.c
# ccflags of upstream's nouveau/Kbuild. -fno-pie as i915/bochs (ttm_pool.c).
# DRM_CLIENT is a hidden symbol only fbdev selects; kdrm_client.c is our client.
FAMCFLAGS_nouveau := -DCONFIG_DRM_CLIENT=1 -DKLD_LX618 -fno-pie -Wno-attributes -I$(LINUX)/$(NVSRC)/include -I$(LINUX)/$(NVSRC)/include/nvkm \
  -I$(LINUX)/$(NVSRC)/nvkm -I$(LINUX)/$(NVSRC)/nvkm/subdev/gsp -I$(LINUX)/$(NVSRC) \
  -DKLD_DRM_PORTIO
# drm/nouveau_mmap.c needs nouveau's own headers.
DRMCFLAGS_nouveau := $(filter-out -DKLD_LX618,$(FAMCFLAGS_nouveau))
# its waits count rounds, not time: see the header.
$(BUILD)/driver/$(NVSRC)/nvkm/subdev/gsp/rm/r535/rpc.o: FAMCFLAGS += -include $(CURDIR)/lx_emul/kimpl/lx_nv_wait.h
# the numbers tests/qemu/gb205.c shares with the driver, from the driver's headers.
.PHONY: model-abi
model-abi: | check-tree
	@for v in 570 535; do $(MUSLCC) $(CFLAGS) $(FAMCFLAGS) -DABI_R$$v -I$(CURDIR) -I$(LINUX)/$(NVSRC)/nvkm/subdev/gsp/rm \
	  -S -o $(BUILD)/gb205_abi_$$v.s tests/qemu/gb205_abi.c || exit 1; done
	@sed -n 's/.*"->\([A-Z0-9_]*\) \(-\{0,1\}[0-9]*\)".*/#define A_\1 \2LL/p' $(BUILD)/gb205_abi_570.s $(BUILD)/gb205_abi_535.s > $(BUILD)/gb205_abi.h
	@wc -l < $(BUILD)/gb205_abi.h
endif
# end
