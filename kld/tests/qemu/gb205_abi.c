// the numbers the qemu gb205 model shares with the driver, taken from the
// driver's own headers so the two cannot drift apart by a typo. compiled to
// assembly only (make driver=nouveau model-abi), never linked.
#include <rm/rm.h>
#include <rm/rpc.h>
#include <rm/gpu.h>
#include <nvif/class.h>
#include <nvhw/drf.h>

#define V(n, v) asm volatile("\n.ascii \"->" #n " %c0\"\n" :: "i"((int)(v)))
#define O(n, t, f) V(n, offsetof(t, f))
#define S(n, t) V(n, sizeof(t))

#ifdef ABI_R570
#include "r570/nvrm/gsp.h"
#include "r570/nvrm/rpcfn.h"
#include "r570/nvrm/msgfn.h"
#include "r570/nvrm/fifo.h"
#include "r570/nvrm/engine.h"
#include "r570/nvrm/gr.h"

void abi(void)
{
	V(FN_EVENT_INIT_DONE, NV_VGPU_MSG_EVENT_GSP_INIT_DONE);
	V(FN_EVENT_RC, NV_VGPU_MSG_EVENT_RC_TRIGGERED);
	V(FN_EVENT_OS_ERROR, NV_VGPU_MSG_EVENT_OS_ERROR_LOG);
	O(FMC_GSPRM_DESC, GSP_FMC_BOOT_PARAMS, bootGspRmParams.gspRmDescOffset);
	O(FMC_GSPRM_DESC_SIZE, GSP_FMC_BOOT_PARAMS, bootGspRmParams.gspRmDescSize);
	O(FMC_BOOT_ARGS, GSP_FMC_BOOT_PARAMS, gspRmParams.bootArgsOffset);
	V(WPR_MAGIC_LO, (u32)GSP_FW_WPR_META_MAGIC);
	V(WPR_MAGIC_HI, (u32)(GSP_FW_WPR_META_MAGIC >> 32));
	V(WPR_REVISION, GSP_FW_WPR_META_REVISION);
	S(WPR_SIZE, GspFwWprMeta);
	O(WPR_O_MAGIC, GspFwWprMeta, magic);
	O(WPR_O_REVISION, GspFwWprMeta, revision);
	O(WPR_O_RADIX3, GspFwWprMeta, sysmemAddrOfRadix3Elf);
	O(WPR_O_ELF_SIZE, GspFwWprMeta, sizeOfRadix3Elf);
	O(WPR_O_BL, GspFwWprMeta, sysmemAddrOfBootloader);
	O(WPR_O_BL_SIZE, GspFwWprMeta, sizeOfBootloader);
	O(WPR_O_SIG, GspFwWprMeta, sysmemAddrOfSignature);
	O(WPR_O_SIG_SIZE, GspFwWprMeta, sizeOfSignature);
	O(RMARGS_SHM, GSP_ARGUMENTS_CACHED, messageQueueInitArguments.sharedMemPhysAddr);
	O(RMARGS_PTES, GSP_ARGUMENTS_CACHED, messageQueueInitArguments.pageTableEntryCount);
	O(RMARGS_CMDQ, GSP_ARGUMENTS_CACHED, messageQueueInitArguments.cmdQueueOffset);
	O(RMARGS_STATQ, GSP_ARGUMENTS_CACHED, messageQueueInitArguments.statQueueOffset);
	S(SYSINFO_SIZE, GspSystemInfo);
	O(SYSINFO_BAR0, GspSystemInfo, gpuPhysAddr);
	O(SYSINFO_BAR1, GspSystemInfo, gpuPhysFbAddr);
	O(SYSINFO_BAR2, GspSystemInfo, gpuPhysInstAddr);
	O(SYSINFO_DEVID, GspSystemInfo, PCIDeviceID);
	S(STATIC_SIZE, GspStaticConfigInfo);
	O(STATIC_HCLIENT, GspStaticConfigInfo, hInternalClient);
	O(STATIC_HDEVICE, GspStaticConfigInfo, hInternalDevice);
	O(STATIC_HSUBDEVICE, GspStaticConfigInfo, hInternalSubdevice);
	O(STATIC_BAR1PDE, GspStaticConfigInfo, bar1PdeBase);
	O(STATIC_BAR2PDE, GspStaticConfigInfo, bar2PdeBase);
	O(STATIC_NUMFB, GspStaticConfigInfo, fbRegionInfoParams.numFBRegions);
	O(STATIC_FB0, GspStaticConfigInfo, fbRegionInfoParams.fbRegion);
	S(FBREG_SIZE, ((GspStaticConfigInfo *)0)->fbRegionInfoParams.fbRegion[0]);
	V(FBREG_BASE, offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0].base) - offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0]));
	V(FBREG_LIMIT, offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0].limit) - offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0]));
	V(FBREG_RESERVED, offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0].reserved) - offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0]));
	V(FBREG_COMPR, offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0].supportCompressed) - offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0]));
	V(FBREG_ISO, offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0].supportISO) - offsetof(GspStaticConfigInfo, fbRegionInfoParams.fbRegion[0]));
	O(STATIC_WPR_NONWPR, GspStaticConfigInfo, fwWprLayoutOffset.nonWprHeapOffset);
	O(STATIC_WPR_FRTS, GspStaticConfigInfo, fwWprLayoutOffset.frtsOffset);
	V(MC_CE0, MC_ENGINE_IDX_CE0);
	V(MC_GR0, MC_ENGINE_IDX_GR0);
	V(MC_GSP, MC_ENGINE_IDX_GSP);
	V(RM_ENG_GR0, RM_ENGINE_TYPE_GR0);
	V(RM_ENG_COPY0, RM_ENGINE_TYPE_COPY0);
	V(NV2080_ENG_GR0, NV2080_ENGINE_TYPE_GR0);
	V(NV2080_ENG_COPY0, NV2080_ENGINE_TYPE_COPY0);
	S(CHAN_SIZE, NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS);
	O(CHAN_GPFIFO, NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS, gpFifoOffset);
	O(CHAN_ENTRIES, NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS, gpFifoEntries);
	O(CHAN_FLAGS, NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS, flags);
	O(CHAN_VAS, NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS, hVASpace);
	O(CHAN_ENGINE, NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS, engineType);
	O(CHAN_INST, NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS, instanceMem.base);
	O(CHAN_USERD, NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS, userdMem.base);
	V(CHAN_F_USERD_IDX_LO, DRF_LO(NVOS04_FLAGS_CHANNEL_USERD_INDEX_VALUE));
	V(CHAN_F_USERD_PAGE_LO, DRF_LO(NVOS04_FLAGS_CHANNEL_USERD_INDEX_PAGE_VALUE));
	V(CHAN_F_USERD_IDX_MASK, DRF_MASK(NVOS04_FLAGS_CHANNEL_USERD_INDEX_VALUE));
	V(CHAN_F_USERD_PAGE_MASK, DRF_MASK(NVOS04_FLAGS_CHANNEL_USERD_INDEX_PAGE_VALUE));
	S(RC_SIZE, rpc_rc_triggered_v17_02);
	O(RC_ENGINE, rpc_rc_triggered_v17_02, nv2080EngineType);
	O(RC_CHID, rpc_rc_triggered_v17_02, chid);
	O(RC_TYPE, rpc_rc_triggered_v17_02, exceptType);
	O(RC_FAULT_LO, rpc_rc_triggered_v17_02, mmuFaultAddrLo);
	O(RC_FAULT_HI, rpc_rc_triggered_v17_02, mmuFaultAddrHi);
	V(CMD_FALCON_INFO, NV2080_CTRL_CMD_GPU_GET_CONSTRUCTED_FALCON_INFO);
	V(CMD_GPC_INFO, NV2080_CTRL_CMD_GPU_GET_FERMI_GPC_INFO);
	O(GPC_INFO_MASK, NV2080_CTRL_GPU_GET_FERMI_GPC_INFO_PARAMS, gpcMask);
	V(CMD_TPC_INFO, NV2080_CTRL_CMD_GPU_GET_FERMI_TPC_INFO);
	O(TPC_INFO_MASK, NV2080_CTRL_GPU_GET_FERMI_TPC_INFO_PARAMS, tpcMask);
	V(CMD_GR_CTXBUFS, NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO);
	O(GR_CTXBUF0, NV2080_CTRL_INTERNAL_STATIC_GR_GET_CONTEXT_BUFFERS_INFO_PARAMS, engineContextBuffersInfo[0].engine[0].size);
	V(GR_CTXBUF_STRIDE, offsetof(NV2080_CTRL_INTERNAL_STATIC_GR_GET_CONTEXT_BUFFERS_INFO_PARAMS, engineContextBuffersInfo[0].engine[1]) - offsetof(NV2080_CTRL_INTERNAL_STATIC_GR_GET_CONTEXT_BUFFERS_INFO_PARAMS, engineContextBuffersInfo[0].engine[0]));
	V(GR_CTXBUF_N, ARRAY_SIZE(((NV2080_CTRL_INTERNAL_STATIC_GR_GET_CONTEXT_BUFFERS_INFO_PARAMS *)0)->engineContextBuffersInfo[0].engine));
}
#else
#include "r535/nvrm/alloc.h"
#include "r535/nvrm/ctrl.h"
#include "r535/nvrm/bar.h"
#include "r535/nvrm/rpcfn.h"
#include "r535/nvrm/fifo.h"
#include "r535/nvrm/gsp.h"
#include "r535/nvrm/vmm.h"
#include "r535/nvrm/ce.h"
#include "r535/nvrm/event.h"
#include "r535/nvrm/device.h"
#include "r535/nvrm/client.h"

void abi(void)
{
	V(CMD_PROMOTE_CTX, NV2080_CTRL_CMD_GPU_PROMOTE_CTX);
	S(LIBOS_SIZE, LibosMemoryRegionInitArgument);
	O(LIBOS_O_ID8, LibosMemoryRegionInitArgument, id8);
	O(LIBOS_O_PA, LibosMemoryRegionInitArgument, pa);
	O(LIBOS_O_SIZE, LibosMemoryRegionInitArgument, size);
	S(TXHDR_SIZE, msgqTxHeader);
	O(TX_O_SIZE, msgqTxHeader, size);
	O(TX_O_MSGSIZE, msgqTxHeader, msgSize);
	O(TX_O_MSGCOUNT, msgqTxHeader, msgCount);
	O(TX_O_WPTR, msgqTxHeader, writePtr);
	O(TX_O_FLAGS, msgqTxHeader, flags);
	O(TX_O_RXHDR, msgqTxHeader, rxHdrOff);
	O(TX_O_ENTRY, msgqTxHeader, entryOff);
	V(FN_FREE, NV_VGPU_MSG_FUNCTION_FREE);
	V(FN_UPDATE_BAR_PDE, NV_VGPU_MSG_FUNCTION_UPDATE_BAR_PDE);
	V(FN_CONTINUATION, NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD);
	V(FN_SET_SYSTEM_INFO, NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO);
	V(FN_SET_REGISTRY, NV_VGPU_MSG_FUNCTION_SET_REGISTRY);
	V(FN_STATIC_INFO, NV_VGPU_MSG_FUNCTION_GET_GSP_STATIC_INFO);
	V(FN_ALLOC, NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC);
	V(FN_CONTROL, NV_VGPU_MSG_FUNCTION_GSP_RM_CONTROL);
	V(FN_UNLOAD, NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER);
	O(ALLOC_CLIENT, rpc_gsp_rm_alloc_v03_00, hClient);
	O(ALLOC_PARENT, rpc_gsp_rm_alloc_v03_00, hParent);
	O(ALLOC_OBJECT, rpc_gsp_rm_alloc_v03_00, hObject);
	O(ALLOC_CLASS, rpc_gsp_rm_alloc_v03_00, hClass);
	O(ALLOC_STATUS, rpc_gsp_rm_alloc_v03_00, status);
	O(ALLOC_PSIZE, rpc_gsp_rm_alloc_v03_00, paramsSize);
	O(ALLOC_PARAMS, rpc_gsp_rm_alloc_v03_00, params);
	O(CTRL_CLIENT, rpc_gsp_rm_control_v03_00, hClient);
	O(CTRL_OBJECT, rpc_gsp_rm_control_v03_00, hObject);
	O(CTRL_CMD, rpc_gsp_rm_control_v03_00, cmd);
	O(CTRL_STATUS, rpc_gsp_rm_control_v03_00, status);
	O(CTRL_PSIZE, rpc_gsp_rm_control_v03_00, paramsSize);
	O(CTRL_PARAMS, rpc_gsp_rm_control_v03_00, params);
	O(FREE_ROOT, rpc_free_v03_00, params.hRoot);
	O(FREE_OLD, rpc_free_v03_00, params.hObjectOld);
	O(BARPDE_TYPE, rpc_update_bar_pde_v15_00, info.barType);
	O(BARPDE_VALUE, rpc_update_bar_pde_v15_00, info.entryValue);
	O(BARPDE_SHIFT, rpc_update_bar_pde_v15_00, info.entryLevelShift);
	V(BARPDE_BAR2, NV_RPC_UPDATE_PDE_BAR_2);
	V(CMD_INTR_TABLE, NV2080_CTRL_CMD_INTERNAL_INTR_GET_KERNEL_TABLE);
	O(INTR_LEN, NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, tableLen);
	O(INTR_0, NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, table[0]);
	V(INTR_STRIDE, offsetof(NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, table[1]) - offsetof(NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, table[0]));
	V(INTR_O_ENG, offsetof(NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, table[0].engineIdx) - offsetof(NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, table[0]));
	V(INTR_O_STALL, offsetof(NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, table[0].vectorStall) - offsetof(NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, table[0]));
	V(INTR_O_NONSTALL, offsetof(NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, table[0].vectorNonStall) - offsetof(NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE_PARAMS, table[0]));
	V(CMD_DEVINFO, NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE);
	O(DEVINFO_N, NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS, numEntries);
	O(DEVINFO_0, NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS, entries[0]);
	V(DEVINFO_STRIDE, offsetof(NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS, entries[1]) - offsetof(NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS, entries[0]));
	V(DEVINFO_DATA, offsetof(NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS, entries[0].engineData) - offsetof(NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS, entries[0]));
	V(EI_DESC, ENGINE_INFO_TYPE_ENG_DESC);
	V(EI_RMTYPE, ENGINE_INFO_TYPE_RM_ENGINE_TYPE);
	V(EI_RUNLIST, ENGINE_INFO_TYPE_RUNLIST);
	V(EI_PRIBASE, ENGINE_INFO_TYPE_RUNLIST_PRI_BASE);
	V(CMD_CE_FAULTBUF, NV2080_CTRL_CMD_CE_GET_FAULT_METHOD_BUFFER_SIZE);
	V(CMD_CHAN_BIND, NVA06F_CTRL_CMD_BIND);
	V(CMD_CHAN_SCHED, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE);
	O(CHAN_SCHED_ENABLE, NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS, bEnable);
	V(CMD_VAS_COPY_PDES, NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES);
	O(COPY_PDES_L0, NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS, levels[0].physAddress);
	O(COPY_PDES_N, NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS, numLevelsToCopy);
	V(CMD_VAS_SET_PD, NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY);
	O(SET_PD_ADDR, NV0080_CTRL_DMA_SET_PAGE_DIRECTORY_PARAMS, physAddress);
	O(SET_PD_VAS, NV0080_CTRL_DMA_SET_PAGE_DIRECTORY_PARAMS, hVASpace);
	V(CMD_VAS_UNSET_PD, NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY);
	O(UNSET_PD_VAS, NV0080_CTRL_DMA_UNSET_PAGE_DIRECTORY_PARAMS, hVASpace);
	V(CMD_EVENT_SET, NV2080_CTRL_CMD_EVENT_SET_NOTIFICATION);
	V(CLS_ROOT, NV01_ROOT);
	V(CLS_DEVICE, NV01_DEVICE_0);
	V(CLS_SUBDEVICE, NV20_SUBDEVICE_0);
	V(CLS_VASPACE, FERMI_VASPACE_A);
	V(CLS_EVENT, NV01_EVENT_KERNEL_CALLBACK_EX);
	V(CLS_GPFIFO, BLACKWELL_CHANNEL_GPFIFO_B);
	V(CLS_COPY, BLACKWELL_DMA_COPY_B);
	V(CLS_3D, BLACKWELL_B);
	V(CLS_COMPUTE, BLACKWELL_COMPUTE_B);
	V(CLS_2D, FERMI_TWOD_A);
	V(CLS_I2M, BLACKWELL_INLINE_TO_MEMORY_A);
}
#endif
