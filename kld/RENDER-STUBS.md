# i915 render-path stubs (execbuf, PPGTT, contexts, GuC load, submission)

Static analysis of the stubbed surface of the i915 KLD family. The census below is an
older snapshot. Since then the render path has been run on the model (glmark2 and
eglinfo), and several stubs named here are now implemented in `kld/drm/i915_kapi.c`
(`shmem_read_mapping_page_gfp`, `stop_machine`, `nsecs_to_jiffies`, `queue_rcu_work`,
`synchronize_srcu_expedited`, the bit wait). The current Mesa 25.2.7 source reading is
in the section "Render ioctls and params" below.

## Census of this tree

`make -C kld driver=i915 LINUX=<configured 6.12.99> census`:

```
external symbols needed : 838
IMPLEMENTED (shim, real): 601
STUBBED (aborts)        : 112
STUBBED AS DATA (read)  : 0
MISSING (no provider)   : 0
real coverage           : 86%
```

(The kld_gpu notes' last numbers were 593/120/85%; the difference is the
families merged since, and nothing new is on this path.)

## Method

Every symbol in `kld/build/i915/census_stubbed.txt` was grepped over the i915
source. The render path is the closure a userspace 3D client drives:
`i915_gem_execbuffer.c`, `i915_gem_context.c`, `gem/*` (object/pages/vma/
domain/mman/userptr), `i915_request.c`, `i915_vma.c`, `i915_scheduler.c`,
`gt/intel_{context,gtt,engine_*,ring,lrc,execlists_submission,gt}.c` and
`gt/uc/intel_{guc,guc_submission,guc_fw,guc_ads,uc,uc_fw,huc}.c`.

That leaves **34 of the 112** stubs with a reference from those files. The
other 78 are in code the render path does not call (debugfs, pinctrl, hwmon,
agp, PXP, selftests, GVT, display-only helpers, pre-PCH GMCH, dGFX local
memory).

## The 34, grouped by what they gate

| stub | referenced from | on the render path? | hardware-free to implement? |
|---|---|---|---|
| `stop_machine` | `i915_vma.c`, `gt/intel_gtt.c`, `gt/intel_reset.c`, `gem/i915_gem_stolen.c`, `gem/i915_gem_shrinker.c`, `i915_gem.c`, `i915_gem_gtt.c` | yes for GGTT updates, GT reset, shrinker; **not observed** on the model's probe/modeset path | yes: run `fn(arg)` inline (a container has no other CPUs' mappings to stop). Needs a model run that actually resets/shrinks to be honest. |
| `queue_rcu_work` | `gt/intel_execlists_submission.c` | execlists submission. ARL (`mtl_info`) uses **GuC submission**, so this backend is not the active one; linked, not driven | yes: queue the work immediately (no RCU grace period has meaning here). Only testable if a GuC-less fallback selects execlists, which i915 does not on this part. |
| `relay_open/close/flush/buf_full` | `gt/uc/intel_guc_log.c` | GuC log buffer. Reached when GuC loads and logging is enabled | as no-ops: yes (debug-only). Real relay is a ring buffer; a no-op loses GuC logs, nothing functional. Needs the GuC path (laptop) to prove reachability. |
| `shmem_read_mapping_page_gfp` | `gt/shmem_utils.c` | **the highest-value one**: `intel_uc_fw` copies firmware through `shmem_utils` (`shmem_read`/`shmem_pin_map`). The container has an shmem model (`lx_drm_mm.c`), so this can be implemented honestly; it is on the **GuC/HuC firmware load** path | yes in principle (return the shim's page for the mapping), but only the laptop has a GuC to load into; QEMU cannot prove it. |
| `find_vma`, `vm_mmap` | `gem/i915_gem_mman.c` | GEM mmap. The KLD vma path uses the container's fake vma (`drm_gem_mmap`/`vm_ops->fault`), not `find_vma`/`vm_mmap`; tests 3/7 mmap real objects without hitting them | yes as shim lookups, but dead on this path: implementing would add untested code. |
| `vmap_pfn` | `gem/i915_gem_pages.c` | mapping a pfN range (phys pages, e.g. a stolen/local object) | needs the object-frame mapping the shim already has; only reached for objects with a phys page list, not our shmem objects. |
| `clear_page_dirty_for_io`, `unlock_page` | `gem/i915_gem_shmem.c` | shmem page release; the KLD shim owns these pages, the upstream path is not used | no: the shim path replaces it; wiring upstream shmem page handling in is work, not a two-line stub. |
| `nsecs_to_jiffies` | `gem/i915_gem_wait.c` | waits/timeouts on objects/fences | yes (trivial conversion), but this is exactly the wait-path area with the open finding below; needs a wait test. |
| `synchronize_srcu_expedited` | `gt/intel_reset.c` | GT reset | yes as a barrier no-op; needs a reset to be proved. |
| `cpufreq_cpu_get/put` | `gt/intel_llc.c` | LLC/RING frequency setup; with the GT wedged and no local memory this path is not driven on the model | no: it reports real CPU frequency policy; a no-op would lie to the driver. |
| `auxiliary_device_init` | `gt/intel_gsc.c` | GSC (MTL+) auxiliary device; probe did **not** reach it in the model runs (no stub hits there) | no: needs an auxiliary bus/device model. |
| `mmu_interval_notifier_insert/remove`, `mmu_interval_read_begin`, `pin_user_pages_fast`, `unpin_user_pages` | `gem/i915_gem_userptr.c` | userptr GEM objects. A compositor/Mesa allocates with GEM_CREATE(_EXT) or dma-buf imports, not userptr, so this is off the tested path | no: this is real MMU-notifier + user-page work, not a stub to fake. |
| `intel_gmch_probe/remove/enable_gtt/gtt_*` (7) | `gt/intel_ggtt_gmch.c` | GMCH GTT is gen2-4 hardware; ARL never selects it | no-op would be wrong; not built for this part's probe. |
| `pci_assign_unassigned_bus_resources`, `pci_resize_resource`, `pci_release_resource`, `pci_rebar_get_possible_sizes` | `gt/intel_region_lmem.c` | dGFX local memory. ARL iGPU registers **one SYSTEM region** (QUERY MEMORY_REGIONS reports one), so no LMEM path | no: PCI resource management, no hardware-free meaning. |

## Why none is implemented

Each "yes" entry is either dead on the paths the model actually drives
(`find_vma`/`vm_mmap`/`vmap_pfn`/`queue_rcu_work`), or needs the GuC/reset path
that only the laptop has (`shmem_read_mapping_page_gfp`, `stop_machine`,
`synchronize_srcu_expedited`, `relay_*`). Adding them without a run that
reaches them would be untested code, and the census already shows 0 stub hits
on the display + /dev/dri paths the model proves. The right next step is on
the laptop: `dmesg | grep -i i915`, then one execbuf from a Mesa client, and
see which of these actually abort. `lx_stubs_gen` logs `[kld-stub] <name>` at
the first hit, so the hardware answers it in one run.

## Fence wait finding

The virtio-gpu 2D render test (dri_app test 19) first exposed a real defect. After
TRANSFER_TO_HOST, a NOWAIT poll saw the object signaled in about 10 ms, but a
**blocking** `DRM_IOCTL_VIRTGPU_WAIT` slept its full 15 s `dma_resv` timeout and
returned EBUSY. The fence was signaled, and the sleeper was never woken.

Cause: `dma_fence_default_wait` stores `current` in its stack callback and
`dma_fence_signal` `wake_up_process()`es it from the signaling thread. The
container's upstream headers define `current` as the **shared**
`pcpu_hot.current_task` dummy (`lx_data.c`), so the wake targeted no task. The
shim already had the fix for exactly this class (`lx_emul/shim-timer/asm/
current.h`, used by `kernel/time/timer.c`, `workqueue.c`, `hrtimer.c`).

The fix is in `kld/Makefile`, which compiles `drivers/dma-buf/dma-fence.c` with the
per-thread `current` shim. One `-I$(CURDIR)/lx_emul/shim-timer` goes **before** CFLAGS,
like the timer rule, and it must precede the upstream arch include. On the final
container, test 19's blocking WAIT returns **0 after 0 ms** (it used to return EBUSY
after 15 s). Test 19 passes with pass=48, PRIME/SCM test 15 passes, the Wayland dma-buf
rig passes, the cirrus full-pattern regression passes, and i915's model edp with its
IN_FENCE_FD test 9 gives `all PASS pass=50` with the pipe CRC unchanged. This also
covers i915's blocking waits and syncobj waits.

## Render ioctls and params: iris and anv on MT L / ARL (Mesa 25.2.7 source audit)

Source audit of the Mesa 25.2.7 tree (official `archive.mesa3d.org`
`mesa-25.2.7.tar.xz`, sha512 `87dd815e0d11d6ec0eb969ee93d3f376103bb899d90599e0b7902394e41c58139384df79f89633e132ca969348d3320f55308a74651d409b454d51f1bcda27bc`,
which matches Alpine 3.23 `main/mesa/APKBUILD`; Alpine publishes sha512, not
sha256). It was only read, never built or run. Paths below are relative to the
unpacked `mesa-25.2.7` tree unless they name `kld/` or `third_party/`.
`third_party/linux-6.12.99` is the pinned i915 source the container compiles.
`src/gallium/winsys/iris` issues no ioctls itself; all its work goes through
`src/gallium/drivers/iris` and `src/intel`.

Verdicts: **pass** = upstream fills every field Mesa reads and Mesa continues;
**fallback** = Mesa survives with a reduced path, or this call is not made on
ARL; **FAIL** = Mesa returns an error for that request.

### Ioctls (i915 backend; iris, anv, shared src/intel)

All are dispatched to the real compiled i915/DRM code in the container unless a
KLD refusal is named. `kld/drm/i915_kapi.c:116-126` refuses only four commands,
all with `-ENODEV`: `GEM_USERPTR` (0x33), `PERF_OPEN` (0x36),
`PERF_ADD_CONFIG` (0x37), `PERF_REMOVE_CONFIG` (0x38). No other render ioctl is
refused or faked.

| ioctl | Mesa call sites (file:line) | container return and fields filled | Mesa action / verdict |
|---|---|---|---|
| `DRM_IOCTL_I915_GETPARAM` | wrappers `src/intel/common/i915/intel_gem.c:297,303`, `src/intel/dev/i915/intel_device_info.c:230,239`; callers in the parameter table below | upstream `i915_getparam.c:17-205`; `put_user(value, param->value)`; 0 + value, `-ENODEV` old UMS, `-EINVAL` unknown | parameters below; **pass** except PXP_STATUS and fallback-only ids |
| `DRM_IOCTL_I915_QUERY` | inline `src/intel/common/i915/intel_gem.h:59-96`; callers in the query table below | upstream `i915_query.c:597-641`; two calls per item (length, then data) or one; writes `item.length` and the item struct | query items below; **pass**, PERF_CONFIG **fallback** |
| `DRM_IOCTL_I915_GEM_CREATE` | `src/gallium/drivers/iris/i915/iris_kmd_backend.c:70`; `src/intel/vulkan/i915/anv_kmd_backend.c:59`; `src/intel/dev/i915/intel_device_info.c:431,481` (gen<8 and tiling probe); `src/intel/executor/executor_main.c:250` (standalone tool) | upstream `gem/i915_gem_create.c:225-240`, `i915_gem_publish`; 0, `handle` and rounded `size` | passes; the device-info probes discard the handle after use |
| `DRM_IOCTL_I915_GEM_CREATE_EXT` | iris `i915/iris_kmd_backend.c:133` (ext built 88-135); anv `i915/anv_kmd_backend.c:126` (ext built 92-124) | upstream `gem/i915_gem_create.c:442-495`; parses listed extensions, fills `handle` and `size` | memory regions + SET_PAT **pass**; protected **FAIL** only when requested |
| `DRM_IOCTL_I915_GEM_MMAP_OFFSET` | iris `i915/iris_kmd_backend.c:211`; anv `i915/anv_kmd_backend.c:170` | upstream `gem/i915_gem_mman.c:866-928`; 0, `args->offset`; `UC/WC/WB/FIXED` checked (`PAT` on), mmap faults through KLD shim | **pass**; iris/anv map `WC`, `WB`, iris also `UC`, anv FIXED only for local memory |
| `DRM_IOCTL_I915_GEM_MMAP` | iris `i915/iris_kmd_backend.c:243`; anv `i915/anv_kmd_backend.c:211` | upstream `gem/i915_gem_mman.c:61-115`: returns `-EOPNOTSUPP` on `GRAPHICS_VER_FULL > IP_VER(12,0)` (ARL) before any `vm_mmap`/`find_vma` | **fallback / not called on ARL**: `MMAP_GTT_VERSION` reports 5 so Mesa takes MMAP_OFFSET |
| `DRM_IOCTL_I915_GEM_SET_DOMAIN` | iris `i915/iris_kmd_backend.c:50`; iris `i915/iris_kmd_backend.c:456` (userptr path only) | upstream `i915_gem_set_domain_ioctl`; 0, waits for domain | **pass** |
| `DRM_IOCTL_I915_GEM_MADVISE` | iris `i915/iris_kmd_backend.c:158` | upstream `i915_gem_madvise_ioctl`; 0 and `retained` | **pass** (iris reads `retained`) |
| `DRM_IOCTL_I915_GEM_BUSY` | iris `i915/iris_bufmgr.c:40` | upstream `i915_gem_busy_ioctl`; 0 and `busy` mask | **pass** |
| `DRM_IOCTL_I915_GEM_WAIT` | iris `i915/iris_bufmgr.c:56`; anv `i915/anv_gem.c:83` | upstream `i915_gem_wait_ioctl`; 0 or `-ETIMEDOUT`, writes back `timeout_ns`; dma-fence wake uses per-task `current` (`e4604d6b`) | **pass**; blocking wait wakes correctly |
| `DRM_IOCTL_I915_GEM_SET_TILING` / `GET_TILING` | iris `i915/iris_bufmgr.c:103` / `:76`; anv `i915/anv_gem.c:70` / `:43`; probe `src/intel/dev/i915/intel_device_info.c:447,456` (gen<8), `:489` (all) | upstream `gem/i915_gem_tiling.c:343,426`; 0 and `tiling_mode`/`stride`/`swizzle_mode` when `ggtt->num_fences > 0` (model BAR2 is 256 MiB, so 32 fences); `-EOPNOTSUPP` if no aperture | **pass** on the model; if a system reports no fences Mesa's `has_get_tiling` is false and skips tiling calls (**fallback**) |
| `DRM_IOCTL_I915_GEM_GET_APERTURE` | `src/intel/dev/i915/intel_device_info.c:415` | upstream `i915_gem.c:89`; 0 and `aper_size` | **pass** |
| `DRM_IOCTL_I915_GEM_SET_CACHING` | iris `i915/iris_kmd_backend.c:171`; anv `i915/anv_kmd_backend.c:42` | upstream `i915_gem_set_caching_ioctl`; 0. Mesa only calls when `has_caching_uapi`, which `src/intel/dev/i915/intel_device_info.c:603` clears for DG2+ (ARL) | **fallback / not called on ARL**; upstream would serve it |
| `DRM_IOCTL_I915_GEM_USERPTR` | iris `i915/iris_kmd_backend.c:451`; anv `i915/anv_kmd_backend.c:277` | KLD `kdri_family_refuse` `kld/drm/i915_kapi.c:119` returns `-ENODEV` before i915; `has_userptr_probe` still comes back 1 from GETPARAM | **fallback / FAIL for userptr users**: iris `iris_resource_from_user_memory` gets a null BO (`src/gallium/drivers/iris/iris_resource.c:1279`), anv userptr import fails; ordinary GEM allocations use CREATE/CREATE_EXT |
| `DRM_IOCTL_I915_GEM_CONTEXT_CREATE` / `CONTEXT_CREATE_EXT` | `src/intel/common/i915/intel_gem.c:35,182,263`; iris `i915/iris_batch.c:112,119,192`; anv `i915/anv_queue.c:74,89`, `i915/anv_device.c:286,295` | upstream `gem/i915_gem_context.c:2372` (`i915_gem_context_create_ioctl`); extensions `SETPARAM` (`engines`, `recoverable`, `vm`, `protected`, `low_latency`), fills `ctx_id` | default **pass**; protected flag **FAIL** (PXP off); invalid engine/VM -> `-EINVAL`/`-ENOENT` |
| `DRM_IOCTL_I915_GEM_CONTEXT_DESTROY` | `src/intel/common/i915/intel_gem.c:47`; iris `i915/iris_batch.c:252`; anv `i915/anv_queue.c:107,109,127,130`, `i915/anv_device.c:315` | upstream `gem/i915_gem_context.c:2445`; 0 | **pass** |
| `DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM` | `src/intel/common/i915/intel_gem.c:216`; callers in context-param table | upstream `gem/i915_gem_context.c:2535-2604`; fills `value` and `size` | **pass** |
| `DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM` | `src/intel/common/i915/intel_gem.c:205`; callers in context-param table | upstream `gem/i915_gem_context.c:2608-2638`, `set_proto_ctx_param`/`set_ctx_param`; 0, or `-EINVAL`/`-EPERM`/`-ENODEV` | **pass** except existing-context VM and high priority (**fallback** rows below) |
| `DRM_IOCTL_I915_GEM_VM_CREATE` / `VM_DESTROY` | anv `i915/anv_device.c:389` / `:382` (iris uses its context VM, not VM_CREATE) | upstream `gem/i915_gem_context.c:1808,1851`; 0, `vm_id` filled; PPGTT pages from KLD arena | **pass** |
| `DRM_IOCTL_I915_GEM_EXECBUFFER2` / `EXECBUFFER2_WR` | iris `i915/iris_kmd_backend.c:392`; anv `i915/anv_batch_chain.c:689-690` | upstream `gem/i915_gem_execbuffer.c:3354-3531`; 0, out-fence fd written into `rsvd2` upper 32 bits for WR; `I915_EXEC_FENCE_ARRAY`, `FENCE_OUT`, `NO_RELOC`, `HANDLE_LUT`, `BATCH_FIRST` parsed; anv timeline extension built at `i915/anv_batch_chain.c:561-567` | **pass**; bounds/fence arrays and timeline extension are upstream |
| `DRM_IOCTL_I915_GET_RESET_STATS` | iris `i915/iris_kmd_backend.c:271`; anv `i915/anv_device.c:326` | upstream `gem/i915_gem_context.c:2642`; 0, fills `batch_active`, `batch_pending`, `reset_count` (0 unless CAP_SYS_ADMIN) | **pass**; Mesa only reads the first two |
| `DRM_IOCTL_I915_REG_READ` | `src/intel/common/i915/intel_gem.c:229`; callers `iris/iris_screen.c:510`, `src/intel/vulkan/anv_physical_device.c:2710`, `src/intel/vulkan/anv_device.c:2155` | upstream `i915_ioctl.c:40-94`; whitelist checks; 0 and `val` for `RCS_TIMESTAMP` (model answers), `-EINVAL` otherwise | **pass**; a failure only clears Mesa `has_reg_timestamp` (**fallback**) |
| `DRM_IOCTL_I915_PERF_OPEN` / `ADD_CONFIG` / `REMOVE_CONFIG` | `src/intel/perf/i915/intel_perf.c:91,266,273` (OA/perf tools, not iris/anv default) | KLD `kdri_family_refuse` `kld/drm/i915_kapi.c:120-122` gives `-ENODEV`; `anon_inode_getfd` also `-EOPNOTSUPP` (`:104-107`) | **fallback / FAIL for OA perf**: no perf stream; iris and default anv do not request it |
| `DRM_IOCTL_GEM_CLOSE` | iris `i915/iris_kmd_backend.c:439`, `iris/iris_bufmgr.c:1368`; anv `i915/anv_kmd_backend.c:158`; `src/intel/dev/i915/intel_device_info.c:467,494`; executor `:313` | DRM core `drm_gem_close_ioctl`; 0 | **pass** |
| `DRM_IOCTL_GEM_OPEN` / `GEM_FLINK` | iris `iris/iris_bufmgr.c:1478` / `:2165` | DRM core `drm_gem_open_ioctl` / `drm_gem_flink_ioctl`; 0 and handle/name | **pass**; rare external-name path, not normal iris/anv rendering |
| `DRM_IOCTL_PRIME_HANDLE_TO_FD` / `FD_TO_HANDLE` | `src/intel/vulkan/anv_gem.c:92` / `:106`; iris via libdrm at `iris/iris_bufmgr.c:1440,1994,2134,2218`; iris `iris/iris_bufmgr.c:482` uses syncobj | DRM core prime helpers; 0, fills fd/handle; KLD bridge `kld/drm/kdrm_uapi.c:275-285` exports pages (`cfd_export_segs`) for 0x2d and installs sync files for 0xc1 | **pass** |
| `DRM_IOCTL_SYNCOBJ_CREATE` / `DESTROY` | iris `iris/iris_fence.c:47` / `:59`; probe `src/gallium/drivers/iris/iris_screen.c:587` -> `src/intel/common/intel_gem.c:39,56`; anv `src/util/u_sync_provider.c:25,31` | upstream `drivers/gpu/drm/drm_syncobj.c`; 0, fills `handle` | **pass** |
| `DRM_IOCTL_SYNCOBJ_SIGNAL` / `RESET` | iris `iris/iris_fence.c:99`; anv `u_sync_provider.c:68,74,81` | upstream `drm_syncobj.c`; 0 | **pass** |
| `DRM_IOCTL_SYNCOBJ_WAIT` / `TIMELINE_WAIT` | iris `iris/iris_fence.c:228,321,475`, `iris/iris_bufmgr.c:569`; probe `src/gallium/drivers/iris/iris_screen.c:587` -> `src/intel/common/intel_gem.c:51`; anv `u_sync_provider.c:62,89`, `vk_drm_syncobj.c:204-283` | upstream `drm_syncobj.c`; 0 when signaled, `-ETIME`/`-ETIMEDOUT` on timeout, `WAIT_ALL`, `WAIT_FOR_SUBMIT`, `WAIT_AVAILABLE`; dma-fence `current` wake fix (`e4604d6b`) | **pass**; probe needs `-1/ETIME` for `KERNEL_HAS_WAIT_FOR_SUBMIT` |
| `DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD` / `FD_TO_HANDLE` | iris `iris/iris_fence.c:523,538,564`, `iris/iris_bufmgr.c:482`, `iris/iris_batch.c:869`; anv `u_sync_provider.c:37,43,49,55` | upstream `drm_syncobj.c`; 0, fills fd/handle; KLD bridge handles sync_file/opaque export at `kld/drm/kdrm_uapi.c:275-285` | **pass** |
| `DRM_IOCTL_SYNCOBJ_QUERY` / `TRANSFER` / `TIMELINE_SIGNAL` | anv `src/util/u_sync_provider.c:81,96,103` via `vk_drm_syncobj.c` | upstream `drm_syncobj.c`; 0 and values | **pass**; anv timeline path, not exercised by glmark in this session |
| `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` / `IMPORT_SYNC_FILE` | iris `iris/iris_bufmgr.c:467` / `:507` (only external prime BOs) | upstream dma-buf/sync_file through `kld/drm/kdrm_fence.c:1-4` and `kld/drm/kdrm_uapi.c:604-608`; fills `fd` | **pass**; KLD test 15 and Wayland dma-buf rig cover it |
| `SYNC_IOC_MERGE` | iris `iris/iris_fence.c:493` | upstream sync_file default ioctl through `kld/drm/kdrm_fence.c`; 0, fills `fence` | **pass** |
| `DRM_IOCTL_I915_GETPARAM` old UMS / unknown ids | not called by iris/anv | `i915_getparam.c:25-29,200-204`: `-ENODEV` / `-EINVAL` | **pass** (correct rejection) |
| `DRM_IOCTL_I915_QUERY` bad id / flags | not called by iris/anv | `i915_query.c:604-634`: `-EINVAL` for 0/out of range | **pass** (correct rejection) |
| `DRM_IOCTL_VERSION` and other DRM core setup | libdrm loader, not in Mesa's src/intel/iris calls | DRM core; normal answers | not part of the Mesa i915 render path |

`DRM_IOCTL_INTEL_STUB_DEVINFO` (`src/intel/dev/intel_device_info.c:1871`) is the
noop-drm test shim path under `INTEL_STUB_GPU_JSON`, not a real i915 ioctl; the
container does not enable it.

`src/intel/executor/executor_main.c` is a separate executable, not linked by iris or
anv. Its i915 calls use CREATE (`:250`), MMAP_OFFSET (`:260`), GEM_CLOSE (`:313`),
CONTEXT_CREATE (`:538`), EXECBUFFER2 (`:622`), GEM_WAIT (`:630`), SYNCOBJ_CREATE
(`:645`), SYNCOBJ_WAIT (`:726`) and CONTEXT_DESTROY (`:743`); all are upstream
`pass` like the rows above. `src/intel/common/intel_bind_timeline.c` is Xe-only
(`iris_bufmgr.c:2384`); its syncobj calls are not on the i915 path.

### GETPARAM ids actually issued (every site)

| `I915_PARAM_*` id | Mesa call file:line | container answer (upstream) | Mesa action / verdict |
|---|---|---|---|
| `CS_TIMESTAMP_FREQUENCY` | `src/intel/dev/i915/intel_device_info.c:553` | `i915_getparam.c:186`, `clock_frequency`, 0 | sets timestamp_frequency; on ver>=10 a failure aborts init; **pass** |
| `REVISION` | `src/intel/dev/i915/intel_device_info.c:560` | `i915_getparam.c:34`, `pdev->revision`, 0 | sets revision, 0 if error; **pass** |
| `MMAP_GTT_VERSION` | `src/intel/dev/i915/intel_device_info.c:608` | `i915_getparam.c:116`, returns 5 | sets `has_mmap_offset` and `has_partial_mmap_offset`; **pass** |
| `HAS_USERPTR_PROBE` | `src/intel/dev/i915/intel_device_info.c:612` | `i915_getparam.c:150`, returns 1 | sets `has_userptr_probe`; USERPTR is then refused by KLD; **fallback** for userptr only |
| `HAS_CONTEXT_ISOLATION` | `src/intel/dev/i915/intel_device_info.c:614` | `i915_getparam.c:164`, engine capability | sets flag; **pass** |
| `SLICE_MASK`, `EU_TOTAL`, `SUBSLICE_MASK` | `src/intel/dev/i915/intel_device_info.c:271,275,279` (`getparam_topology`, only when `query_topology` failed and ver<10) | `i915_getparam.c:167,176,82`; on ARL (>=12.55) slice/subslices return `-EINVAL`, `EU_TOTAL` returns `sseu->eu_total` | **fallback / not called on ARL**; query topology succeeds |
| `PXP_STATUS` | `src/intel/common/i915/intel_gem.c:278`; iris `iris/iris_screen.c:588`, `i915/iris_batch.c:108,186` | `i915_getparam.c:111` -> `intel_pxp_get_readiness_status`; `kld/config/i915.config:11` sets `CONFIG_DRM_I915_PXP=n`, so `intel_pxp_is_enabled` is false and the call returns `-ENODEV` | `intel_gem_supports_protected_context` false; protected-context wait/create fails; **FAIL for protected content**, normal contexts unaffected |
| `CHIPSET_ID` | `src/intel/common/i915/intel_gem.c:310` | `i915_getparam.c:31`, `pdev->device` = 0x7d67, 0 | `i915_gem_can_render_on_fd` true; **pass** |
| `HAS_WAIT_TIMEOUT` | `src/intel/vulkan/i915/anv_device.c:75` | `i915_getparam.c:136`, returns 1 | required by anv; missing -> `VK_ERROR_INITIALIZATION_FAILED`; **pass** |
| `HAS_EXECBUF2` | `src/intel/vulkan/i915/anv_device.c:81` | `i915_getparam.c:131`, returns 1 | required; **pass** |
| `MMAP_VERSION` | `src/intel/vulkan/i915/anv_device.c:88` | `i915_getparam.c:127`, returns 1 | checked only when `!has_llc`; **pass** |
| `HAS_EXEC_SOFTPIN` | `src/intel/vulkan/i915/anv_device.c:94` | `i915_getparam.c:142`, returns 1 | required; **pass** |
| `HAS_EXEC_FENCE_ARRAY` | `src/intel/vulkan/i915/anv_device.c:100` | `i915_getparam.c:147`, returns 1 | required; **pass** |
| `HAS_EXEC_ASYNC` | `src/intel/vulkan/i915/anv_device.c:106` | `i915_getparam.c:143`, returns 1 | sets `has_exec_async`; **pass** |
| `HAS_EXEC_CAPTURE` | `src/intel/vulkan/i915/anv_device.c:108` | `i915_getparam.c:145`, returns 1 | sets `has_exec_capture`; **pass** |
| `HAS_EXEC_TIMELINE_FENCES` | `src/intel/vulkan/i915/anv_device.c:125` | `i915_getparam.c:149`, returns 1 | sets `has_exec_timeline`; enables timeline sync type and TR-TT sparse on ver>=12; **pass** |
| `HAS_CONTEXT_FREQ_HINT` | `src/intel/vulkan/i915/anv_queue.c:70` | `i915_getparam.c:158`: 1 when GuC submission, else `-EINVAL` | model uses GuC -> sets low_latency extension if requested; if no GuC Mesa ignores low latency; **pass**, **fallback** without GuC |
| `PERF_REVISION` | `src/intel/perf/i915/intel_perf.c:162` | `i915_getparam.c:192`, `i915_perf_ioctl_version`, 0 | OA/perf tools only; PERF_OPEN refused; **fallback** |

The older list (`NUM_FENCES_AVAIL`, `HAS_LLC`, `HAS_ALIASING_PPGTT`, `HAS_SEMAPHORES`,
`CMD_PARSER_VERSION`, `HAS_GPU_RESET`, `HAS_SCHEDULER`, `HUC_STATUS`, etc.) is not
queried by Mesa 25.2.7 iris/anv; those values come from the static device-info table.
`HUC_STATUS`, `PERF_REVISION`-adjacent query and `OA_TIMESTAMP_FREQUENCY` are not
issued on these paths. All ids above reach upstream `i915_getparam_ioctl`; no KLD
getparam stub.

### Context parameters actually issued

| context param | Mesa call file:line | container answer (upstream) | Mesa action / verdict |
|---|---|---|---|
| `I915_CONTEXT_PARAM_GTT_SIZE` (0x3) | `src/intel/dev/i915/intel_device_info.c:255,601` | `i915_gem_context.c:2549-2556`, fills `value = vm->total`, `size = 0` | sets `devinfo->gtt_size`; **pass** |
| `I915_CONTEXT_PARAM_PRIORITY` (0x6) | set: anv `i915/anv_device.c:52,64,241`, iris `i915/iris_batch.c:56` | `i915_gem_context.c:173-193,927,2238`; 0 for low/medium, `-EPERM` above medium without `CAP_SYS_NICE`, `-EINVAL` out of range | anv probes low..realtime and stops at first failure, advertising capped priority; iris ignores the return except debug; **fallback** for high/realtime, **pass** medium |
| `I915_CONTEXT_PARAM_RECOVERABLE` (0x8) | set: `src/intel/common/i915/intel_gem.c:134`; iris `i915/iris_batch.c:82`; anv `i915/anv_device.c:228` | `i915_gem_context.c:916-926,2227`; 0 | sets unrecoverable contexts as Mesa intends; **pass** |
| `I915_CONTEXT_PARAM_VM` (0x9) | get: `src/intel/dev/i915/intel_device_info.c:601`, iris `i915/iris_bufmgr.c:65`, anv `i915/anv_device.c:128`; create ext: `intel_gem.c:149`; set on existing ctx: iris `i915/iris_batch.c:92` | get returns 0 + `ppgtt` id from `get_ppgtt` (`i915_gem_context.c:1872-1905`); create ext `set_proto_ctx_vm` (`:366-391`) accepts the id; **SETPARAM on an existing context is `-EINVAL`** (`:2258`, not in the switch) | get/create ext **pass**; iris `iris_hw_context_set_vm_id` tries SETPARAM on its non-engines context, logs debug and continues on the default VM: **fallback** |
| `I915_CONTEXT_PARAM_PROTECTED_CONTENT` (0xd) | get: iris `i915/iris_batch.c:228`; create/set: `src/intel/common/i915/intel_gem.c:128,258`, iris `i915/iris_batch.c:178-189` | `proto_context_set_protected` `i915_gem_context.c:253-280`: false is 0; true with PXP disabled is `-ENODEV`; `get_protected` returns the stored flag | default false **pass**; requesting protected returns `-ENODEV` / context create fails: **FAIL** |
| `I915_CONTEXT_PARAM_ENGINES` (0xa) | create ext only: `src/intel/common/i915/intel_gem.c:121` (iris `iris_batch.c:192`, anv `anv_queue.c:74,89`, `anv_device.c:286`) | `set_proto_ctx_engines` (`i915_gem_context.c:941`) consumes class/instance list; GET/SETPARAM on existing context is `-EINVAL` (`:2596,2268`) | **pass** on create ext; not issued through SETPARAM/GETPARAM |
| `I915_CONTEXT_PARAM_LOW_LATENCY` (0xe) | create ext: `src/intel/common/i915/intel_gem.c:140` (only if FREQ_HINT returned 1) | `set_proto_ctx_param` `:909-914`: requires GuC submission, otherwise `-EINVAL`; model uses GuC | **pass** with GuC; not requested when FREQ_HINT failed |
| `I915_CONTEXT_PARAM_SSEU` (0x7) | perf only: `src/intel/perf/i915/intel_perf.c:173,175` | GETPARAM returns user SSEU (`i915_gem_context.c:2538`); perf path refused later | **fallback**; not on iris/anv default path |

### Query items actually issued

| `DRM_I915_QUERY_*` id | Mesa call file:line | container answer and fields Mesa reads | Mesa action / verdict |
|---|---|---|---|
| `TOPOLOGY_INFO` (1) | `src/intel/dev/i915/intel_device_info.c:301` | upstream `i915_query.c:32-99` (`fill_topology_info`, `query_topology_info`); fills `drm_i915_query_topology_info` header (`max_slices`, `max_subslices`, `max_eus_per_subslice`, offsets/strides) and slice/subslice/EU masks from the model's `sseu` | `update_from_topology` uses all fields; **pass** |
| `GEOMETRY_SUBSLICES` (6) | `src/intel/dev/i915/intel_device_info.c:307` | upstream `i915_query.c:101-125`; flags 0 means engine class/instance 0/0 (RCS0); fills the same struct with geometry masks | `update_from_single_slice_topology` reads max counts, offsets and masks; **pass** |
| `ENGINE_INFO` (2) | `src/intel/common/i915/intel_engine.c:72`; anv `src/intel/vulkan/anv_physical_device.c:2775` | upstream `i915_query.c:128-184`; fills `num_engines`, each `engine_class`/`engine_instance`, `flags`, `capabilities`, `logical_instance`; model exposes RCS/CCS/VCS/VECS | Mesa copies class/instance (and gt_id=0); `num_engines > 0` needed by iris engines context; **pass** |
| `MEMORY_REGIONS` (4) | `src/intel/dev/i915/intel_device_info.c:333` | upstream `i915_query.c:460-525`; fills `num_regions` and per-region `memory_class`, `memory_instance`, `probed_size`, `probed_cpu_visible_size`, `unallocated_size`, `unallocated_cpu_visible_size`; ARL model has one SYSTEM region | Mesa takes `klass`/`instance` for CREATE_EXT and sizes/free; **pass** |
| `HWCONFIG_BLOB` (5) | `src/intel/dev/i915/intel_device_info.c:544` | upstream `i915_query.c:532-547`; model GuC action 0x4100 returns the 16-byte blob (`kld/drm/i915_model_guc.c:646`); fills size and bytes | Mesa parses KLV with `intel_hwconfig_process_table`; **pass** |
| `GUC_SUBMISSION_VERSION` (7) | `src/intel/common/i915/intel_engine.c:104` | upstream `i915_query.c:555-583`; fills `branch`, `major`, `minor`, `patch`; returns `-ENODEV` if GuC submission is off | model uses GuC and reports version; Mesa checks >= 1.1.3 for semaphore feature; **pass**, **fallback** (`false`) if GuC is off |
| `PERF_CONFIG` (3) | `src/intel/perf/i915/intel_perf.c:107,130,266` | upstream `i915_query.c:449-457,471-526`; OA configs absent/no perf; can return `-ENODEV`/empty | perf only; OA open refused by KLD; **fallback / FAIL for OA** |
| invalid / out of range item | not called by iris/anv | `i915_query.c:618-628` returns `-EINVAL` | correct rejection |

### mmap flags and create/context extensions actually issued

- **mmap** (`iris_kmd_backend.c:189-213`, `anv_kmd_backend.c:216-240`): Mesa issues
  `I915_MMAP_OFFSET_WC`, `WB`, `UC` (iris only; anv marks UC unreachable),
  `FIXED` (anv local memory only; iris if vram), and legacy `I915_MMAP_WC`/0.
  Container: `i915_gem_mman.c:866-928` handles all offset flags (`-ENODEV` for
  WC/UC if PAT disabled; model has PAT), fills `offset`; mmap faults through the
  KLD shim. **pass** for MMAP_OFFSET; legacy GEM_MMAP is `-EOPNOTSUPP` on ARL
  and never selected (**fallback**).
- **GEM_CREATE_EXT extensions** (`gem/i915_gem_create.c:429-431`):
  - `I915_GEM_CREATE_EXT_MEMORY_REGIONS`: iris `iris_kmd_backend.c:88-93`, anv
    `anv_kmd_backend.c:107`: upstream `set_placements` (`:273`) reads
    `num_regions`/`regions` class+instance; model one SYSTEM region; **pass**.
  - `I915_GEM_CREATE_EXT_SET_PAT`: iris `:129`, anv `:115`: upstream `ext_set_pat`
    (`:398`) reads `pat_index`; `has_set_pat_uapi` true for MTL/ARL; **pass**.
  - `I915_GEM_CREATE_EXT_PROTECTED_CONTENT`: iris `:119`, anv `:122`: upstream
    `ext_set_protected` (`:379`); with PXP off the subsequent context/object use
    fails `-ENODEV`; **FAIL** only for protected allocations.
  - `I915_GEM_CREATE_EXT_FLAG_NEEDS_CPU_ACCESS`: iris `:111`, anv `:95`; set only
    when non-mappable VRAM exists (not on this iGPU); upstream `:451-470` reads it;
    **pass/not set**.
  - unknown extension names -> `-EINVAL`; Mesa never sends one.
  - response: `i915_gem_publish` fills `args->handle` and `args->size`; Mesa reads
    both (`anv_kmd_backend.c:163`), **pass**.
- **context create extensions** (`intel_gem.c:110-195,239-267`): only
  `I915_CONTEXT_CREATE_EXT_SETPARAM` with `ENGINES`, `RECOVERABLE`, `VM`,
  `PROTECTED_CONTENT`, `LOW_LATENCY` (and `I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS`).
  Upstream `i915_gem_context.c:2372-2438` parses them; fills `ctx_id`. Default
  sets **pass**; protected **FAIL** (`-ENODEV`); invalid VM/engine ids return
  `-ENOENT`/`-EINVAL`.
- **execbuffer extension** (anv only): `DRM_I915_GEM_EXECBUFFER_EXT_TIMELINE_FENCES`
  at `src/intel/vulkan/i915/anv_batch_chain.c:561-567`; upstream
  `i915_gem_execbuffer.c` reads `handles_ptr`/`values_ptr`/count; **pass**.
- **syncobj/prime help**: container refusal/errno table is
  `kld/drm/i915_kapi.c:116-126`; PXP disabled at `kld/config/i915.config:11`;
  USERPTR `-ENODEV`; PERF `*` `-ENODEV`; `anon_inode_getfd` `-EOPNOTSUPP`; all
  other rows execute upstream i915/DRM core. `kld/drm/i915_kapi.c:20-112` now
  supplies real `shmem_read_mapping_page_gfp`, `stop_machine`, `nsecs_to_jiffies`,
  `queue_rcu_work`, `synchronize_srcu_expedited`, and the bit wait; there is no
  fake-success render stub.

### Where Mesa fails or falls back (summary of the rows above)

- **FAIL (only when the feature is requested):** protected content (`PXP_STATUS`
  `-ENODEV`; protected context/create extension `-ENODEV`; PXP=n in the
  container); `GEM_USERPTR` (`-ENODEV`, affects iris user-memory resources and
  anv userptr imports, not GEM_CREATE); OA/perf (`PERF_*` `-ENODEV`, not used by
  iris or default anv).
- **fallback, Mesa continues:** legacy `GEM_MMAP` (`-EOPNOTSUPP`, MMAP_OFFSET is
  used); iris SETPARAM `VM` on an existing context (`-EINVAL`, default VM stays);
  high/realtime context priority (`-EPERM` without `CAP_SYS_NICE`, anv caps at
  medium; iris ignores); `HAS_CONTEXT_FREQ_HINT` when GuC is off (no low-latency
  extension); `REG_READ` failure (clears timestamp extension); `GUC_SUBMISSION_VERSION`
  when GuC is off (semaphore feature false); `PERF_REVISION`/`PERF_CONFIG`
  (perf tools only); `SLICE_MASK`/`SUBSLICE_MASK` on ARL (`-EINVAL`, not called
  because topology query works); `SET_CACHING` (not called on DG2+).
- **pass on this container:** all other render ioctls, getparams, query items,
  mmap offsets and default create/context extensions execute upstream i915 code
  and fill the fields Mesa reads. glmark2/eglinfo on the merged kernel use the
  i915 card (`Mesa Intel(R) Graphics (ARL)`), but the Vulkan/anv-only paths
  (`VM_CREATE`, timeline syncobj/execbuffer timeline extension, TR-TT sparse)
  were audited from source here, not exercised by glmark.

