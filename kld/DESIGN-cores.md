# KLD cores: compiling Linux's generic code instead of re-implementing it

Status: design and the first subsystem.
Audience: whoever continues this work. Every number below was measured in this worktree. The
command that produced each one is given, so it can be run again after any change.

The goal is the DDE approach (Genode's `dde_linux` does the same): compile
Linux's own generic code into the container UNMODIFIED, and emulate only a
small, fixed bottom layer (memory, kthreads/locks, time, IRQ, DMA, PCI config,
firmware reads, a few arch bits). Today 18,343 lines of hand-written shim in
`lx_emul/` and `lx_emul/kimpl/` re-implement kernel functions one by one. That
does not scale: every new driver family adds more hand code, and each hand
implementation is a place where Linux semantics can quietly diverge.

The existing `CORELIB_*` lists in `kld/Makefile` are already the seed of this
(the crypto API, ACPICA, i2c core, gpiolib, input core, ACPI battery,
mac80211/cfg80211, drm, and a dozen `lib/` files). This document turns that
seed into a plan with measured cost.

---

## 1. Invariants (do not break)

- The kernel (`src/`) links none of this. A container is an ordinary musl-static
  Kurono ring-3 process. The only kernel interface is the broker (`lx_broker.h`:
  PCI config/BAR grants, MSI/line IRQ, DMA, net ring, firmware file reads).
- Upstream sources are compiled in place from the vendored tree. Never copy and
  patch a Linux file into this repo; adapt with build flags, a force-included
  `#undef` header, or a small bottom-layer provider.
- File paths in `CORELIB_*`, `DRVSRCS_*`, `BUILTIN_*` are relative to `$(LINUX)`.
- A symbol is never stubbed as a function if it is read as data
  (`R_X86_64_PC32/GOTPCREL`, not `PLT32`); `gen_stubs.sh` fails the build for
  those on purpose. Data belongs in a real provider (`lx_data.c` or the core).
- Config changes are census events: `kld/config/kld.config` decides struct
  layouts. Adding a core that needs a config the pinned tree does not have is
  not free; prefer `#undef CONFIG_X` in a core-only header over changing the
  config.

## 2. How a container is built today

`kld/Makefile` (read the header comments, they explain every knob):

1. `KLD_KERNEL_VERSION` pins 6.12.99. `tools/gen_config.sh` configures the
   shared tree under a lock and snapshots only the GENERATED headers into
   `build/kgen` (or `build/kgen-<family>` when `config/<family>.config`
   overlays exist, e.g. i915). No compile reads another worker's generated
   dir.
2. Upper-case variables choose the sources:
   - `DRVDIR_<family>` (wildcard a directory) or `DRVSRCS_<family>` (explicit
     list, used by everything except e1000e/igb/igc/e1000).
   - `CORES_ALL`, `CORELIB_<family>`, `CRYPTOLIB_<family>`: upstream files
     compiled as-is into `build/<family>/core/`.
   - `BUILTIN_<family>`: subset of those compiled WITHOUT `-DMODULE`, matching
     upstream's `obj-y`, because a built-in file may have several
     `module_init`-expanded initcalls in one TU (`__inittest` redefinition) and
     `early_param()` only exists without `MODULE`.
   - `MULTI_<family>`: every object's `module_init` alias gets a unique name
     (`kld_init_<obj>`) so several modules can live in one container.
   - `FAMCFLAGS_<family>`: family-only defines/include dirs.
3. `lx_emul/*.c` is userspace context (no kernel headers). `lx_emul/kimpl/*.c`
   is KERNEL context: compiled with the driver's CFLAGS and headers so the
   compiler checks every prototype. That is where bottom-layer providers and
   remaining hand shims live.
4. After all objects exist, `tools/gen_stubs.sh` emits an aborting stub for
   every function still undefined, then `tools/symcensus.sh` classifies:
   IMPLEMENTED (hand), IMPORTED CORE (upstream), STUBBED, MISSING.
5. `make driver=<f>` links `kld-<f>.elf`. `make driver=<f> census` prints the
   census without linking. Test families (`TEST_<f>`, `kld_test_main`) produce
   an ELF that runs directly on Linux, which is how a subsystem is unit-tested.

## 3. Measured state

`make driver=<f> census LINUX=<configured tree>`:

| family | driver objs | core objs | hand T | needed | impl | core | stubbed | coverage |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| e1000e | 11 | 8 | 714 | 173 | 165 | 8 | 0 | 100% |
| iwlwifi | 130 | 52 | 719 | 380 | 276 | 61 | 43 | 88% |
| i2chid | 44 | 179 | 823 | 452 | 340 | 72 | 40 | 91% |

"hand T" counts global text symbols defined by `kimpl_*.o` (the actual
hand-written kernel surface: locks, work, time, pci, net, dma, irq, ...).

Upstream cores already compiled as-is into the three families, by directory:

| family | core objects |
|---|---|
| e1000e | `lib/` 6, `net/ethernet/eth.c`, `arch/x86/lib/hweight.S` |
| iwlwifi | `crypto/` 21, `lib/` 19, `lib/crypto/` 7, `net/mac80211`+`net/wireless`, `kernel/notifier.c`, `drivers/base/devres.c` |
| i2chid | ACPICA 156, `lib/` 18, `drivers/i2c/i2c-core-*`, `drivers/gpio/gpiolib*`, `drivers/pinctrl/*`, HID, input core, power_supply |

So the "compile Linux code" idea is not new here; what is missing is the
generic subsystems that every driver uses but that today are hand-written:
**driver core, workqueue/timers, skb/netdevice, regmap, firmware loader,
sound/core, usb/core**.

## 4. Measuring the next core: `tools/core_probe.sh`

```
LINUX=/path/to/linux-6.12.99 bash tools/core_probe.sh <family> <src>...
PROBE_BUILTIN=1 ...        # compile as upstream obj-y (no -DMODULE, no alias)
```

It compiles each file with the exact kernel-context flags from the Makefile and
the family's KGEN snapshot, then classifies every undefined symbol:

- *resolved inside set*: one new file calling another (what in-tree does);
- *resolved by family*: the family's existing core+emul objects already provide
  it (this is the payoff of previous imports);
- *libc/compiler*: resolved at link, not a kernel gap;
- **MISSING**: the bottom-layer contract for that subsystem, today.

Build the family first (`make driver=<f> census`) so the family columns are
meaningful. The direct MISSING count is a LOWER BOUND: each missing symbol can
pull more code of its own. The tool prints and saves the exact list
(`build/probe/<family>/missing.txt`).

Two compile facts the probe encodes, learned the hard way:

- A file with more than one `module_init`-expanded initcall, or with
  `early_param()`, must be built WITHOUT `-DMODULE` (`PROBE_BUILTIN=1`,
  `BUILTIN_<family>` in the Makefile). Otherwise: `redefinition of __inittest`,
  or `expected declaration specifiers before string constant` at
  `early_param(...)`.
- Kbuild adds `-I$(src)` for some files (regmap's checked-in `trace.h`); the
  probe always adds it.

`lib/list_debug.c` does not compile with the current `CONFIG_DEBUG_LIST`
headers (`__list_valid_slowpath` unknown type) and is not needed yet.

## 5. Candidate matrix (measured direct contracts)

All counts are this worktree, family `e1000e`/`i2chid` as noted.

| subsystem | files measured | compile | MISSING | comment |
|---|---|---:|---:|---|
| pure `lib/` set (rbtree, maple_tree, refcount, hexdump, win_minmax, percpu_counter, plist, bitrev, crc-ccitt, crc-itu-t) | 11 | 10/11 | **4** | cheapest win; maple/rbtree are needed by regmap and every core |
| `drivers/base/regmap` + `lib/maple_tree.c` + `lib/rbtree.c` | 7 | 7/7 | **8** | measured in `i2chid` (i2c/devres already provided). This session's target |
| `drivers/base/regmap` (no libs) | 5 | 5/5 | 12 | 8 above + mas_*/`__mt_destroy` from maple_tree |
| `drivers/base/regmap` raw against e1000e | 7 | 7/7 | 43 | i2c, devres, rb, maple, debugfs, seq_file |
| `drivers/base/firmware_loader/main.c` | 1 | 1/1 | **27** | creds, devres, async, PM/syscore notifiers, initramfs |
| `net/core/skbuff.c`+`gso.c`+`tso.c`+`hotdata.c` | 4 | 4/4 | **49** | removes ~10 iwlwifi stubs and the hand skb core |
| `net/core/skbuff.c` alone | 1 | 1/1 | 49 | gso/tso are nearly free on top |
| `net/core/dev.c` (whole netdevice core) | 1 | 1/1 | **121** | netns, sysfs, rtnl, qdisc, xdp, audit, bpf |
| `kernel/workqueue.c`+`kernel/time/timer.c`+`kernel/time/hrtimer.c` | 3 | 3/3 | **84** | pulls scheduler/percpu/softirq/tick (see 6.3) |
| `drivers/base/core.c`+`driver.c`+`bus.c`+`class.c`+`dd.c`+`attribute_container.c` | 6 | 6/6 built-in | **152** | device PM, sysfs, fwnode, devtmpfs, async, notifier |
| `sound/core` init/sound/memalloc/pcm/pcm_native/control/info | 7 | 7/7 | **115** | file ops, dma pages, kcontrols, procfs |
| `drivers/usb/core` usb/driver/hcd/message/urb/config/generic | 7 | 7/7 | **93** | usbfs/file, sysfs, hcd glue, PM |
| `kernel/params.c`+`lib/vsprintf.c`+`lib/kobject_uevent.c` | 3 | 3/3 built-in | 13 (+netlink) | sscanf/param_ops/_ctype; kobject_uevent needs netlink |

Not measured file-by-file (whole-module imports already working): input core,
i2c core, gpiolib, pinctrl core, HID core, ACPI battery/power_supply, crypto,
drm core/kms, mac80211/cfg80211.

### Ranking by "payoff per unit of bottom layer"

1. **`lib/` pure helpers**: 4 symbols, needed by every later core.
2. **regmap**: 8 symbols in `i2chid`, a real subsystem used by the
   DesignWare i2c controller and by most future HDA/codec/sensor drivers.
3. **skbuff/gso/tso**: 49 symbols, but 6-10 iwlwifi stubs disappear and the
   hand `lx_net.c` skb core (about 40 functions) goes away; needed by every
   Ethernet/Wi-Fi driver.
4. **firmware_loader**: 27 symbols; replaces `lx_firmware.c` and gives the
   real cache/fallback/direct-load paths iwlwifi expects.
5. **workqueue + timers**: 84 symbols, plus a scheduler/percpu/softirq/tick
   base. This is the biggest piece, and a multi-session project.
6. **driver core**: 152 symbols, blocked behind sysfs/devtmpfs/device-PM
   design decisions; do after the thread/time base exists.
7. **sound/core, usb/core**: large, and each needs its own character-device
   and DMA story; later.

This is why the first implementation is regmap, not driver core + workqueue +
timers: the measured closure of the latter is 236 direct symbols and the
secondary closure needs a real scheduler inside the container. Regmap is a
subsystem whose whole point is a small, documented bus interface, so it fits a
container with a one-shot bottom layer.

## 6. Bottom-layer contracts (what the emulation must provide)

### 6.1 regmap (this session)

Measured in `i2chid` after importing `lib/maple_tree.c` + `lib/rbtree.c`:

```
kmem_cache_alloc_bulk_noprof  kmem_cache_free_bulk   (maple tree nodes)
kmemdup_array                                       (regmap raw write)
regmap_debugfs_exit regmap_debugfs_init regmap_debugfs_initcall
seq_printf single_open                              (regcache-rbtree debugfs)
```

Implemented (all in this repo, no upstream edit):

- `lx_emul/kimpl/lx_undef_regmap.h`: `#undef CONFIG_DEBUG_FS`, force-included
  only for the regmap objects. `internal.h` then supplies static inline no-ops
  and `regcache-rbtree.c` drops its debugfs code, which removes all five
  debugfs/seq symbols. Every regmap TU sees the same undef, so `struct regmap`
  stays consistent; no other file includes `internal.h`.
- `kmemdup_array`: real implementation next to `kmemdup_noprof` in
  `lx_device.c` (overflow check, `mm/util.c` semantics).
- `kmem_cache_alloc_bulk`/`free_bulk`/`kmem_cache_size`: real providers in
  `lx_mem.c`, looping the existing allocator (all-or-nothing, as upstream).
- `maple_tree_init()` is called from `lx_corelib_init()`: upstream calls it
  from `init/main.c`; without it the maple node cache is NULL and
  `regcache_maple_init` fails with -ENOMEM. `radix_tree_init` was already
  handled there the same way.
- `dev_get_regmap`/`regmap_*`: provided by the real core; the hand
  `lx_regmap.c` is filtered out for the regmap families (`REGMAP_FAMILIES`),
  not deleted (other families still link it, and deleting it would be a
  needless cross-family change).

Measured after the switch (`make driver=i2chid census`):

| | before | after |
|---|---:|---:|
| IMPLEMENTED (shim) | 340 | 336 |
| IMPORTED CORE | 72 | 77 |
| STUBBED | 40 | 39 (`kmemdup_array` became real) |
| MISSING | 0 | 0 |

`make driver=regmaptest` builds a host-run container that exercises
`regmap_read/write`, `update_bits`, bulk, bounds and all three cache backends
(flat, rbtree, maple); `tests/regress_regmap.sh` is the one-line check. It
passes 26/26 on Linux. i2chidsim (the QEMU model test) cannot be built in this
container, because its generated ACPI-table blob needs the owner's capture dir.

### 6.2 skb/net core (e1000e and iwlwifi)

`net/core/skbuff.c`, `gso.c`, `tso.c`, `hotdata.c` are compiled into the e1000e and iwlwifi
families (`SKB_CORE_SRCS`/`SKB_CORE_LIBS`, `SKB_UPCORE_FAMILIES`, `-DKLD_SKB_UPSTREAM` compiling
the hand skb half of `lx_net.c` out). Measured: e1000e impl/core goes from 165/8 to 153/20 (0
stubs, 100%); iwlwifi goes from 277/61/42 to 257/91/32 (91%, 10 stubs dropped).
`driver=skbtest` passes 16/16 on Linux, and `regress_e1000e.sh` passes (DHCP and HTTP through the
upstream core and the new page-frag allocator). The remaining skb-named stubs are in
`net/core/dev.c` (dev_queue_xmit, netif_receive_skb_list, skb_checksum_help, csum_hwoffload_help,
napi_get_frags) and flow_dissector. That is the netdevice core, the "net core" follow-up in
section 6.2, not skbuff.c.

Their direct contract, as first measured, was:

- importable now: `rb_erase/rb_first/rb_next` (`lib/rbtree.c`), `xas_find`
  (`lib/xarray.c`, already in most families), `kmem_cache_*_bulk/size`
  (`lx_mem.c`), `nr_cpu_ids`, `rcuref_get_slowpath` (`lx_data.c`/`lx_sync.c`);
- real bottom layer: `__page_frag_alloc_align`, `page_frag_free`,
  `sk_page_frag_refill` (page arena + `struct page` from `lx_dma`),
  `skb_network_protocol`, `skb_warn_bad_offload`, `netdev_rx_csum_fault`
  (kept from the hand net shim);
- legitimately inert in this container: the user-copy family
  (`csum_and_copy_from_user`, `iov_iter_*`, `__zerocopy_sg_from_iter`,
  `nosteal_pipe_buf_ops`, `splice_to_pipe`), credentials/caps
  (`capable`, `file_ns_capable`, `init_user_ns`, `free_uid`), dst/xfrm/nf
  hooks (`dst_release`, `__xfrm_state_destroy`, `nf_conntrack_destroy`),
  and sock ownership destructors (`sock_wfree`, `__sock_wfree`, `sock_efree`,
  `sock_edemux`, `sk_free`, `sk_error_report`, `skb_set_owner_w`,
  `sock_sendmsg`, `sock_no_sendmsg_locked`). The container's datapath hands
  frames to the kernel broker, never to a socket; these must be documented
  no-ops, not guesses.

Mapping from `lx_net.c` (80 global text symbols): the ~40 skb functions
(`__alloc_skb`, `kfree_skb`, `skb_copy`, `skb_clone`, `skb_put/pull/trim`,
`skb_copy_bits`, `skb_checksum*`, `skb_to_sgvec`, `skb_copy_expand`,
`pskb_*`, `skb_seq_*`, ...) are deleted in favour of upstream; `netdev_*`,
NAPI, BQL glue, ethtool and the broker ring stay hand-written (they are the
container boundary). The removal must be proven by the e1000e QEMU
regression, not only by the census.

### 6.3 workqueue + timers

`kernel/workqueue.c`, `kernel/time/timer.c`, `kernel/time/hrtimer.c` need these
classes of bottom layer (all currently in `lx_sched.c`, `lx_work.c`,
`lx_time.c`, `lx_rcu.c`, `lx_irq.c`):

- per-cpu: `nr_cpu_ids`, `cpu_bit_bitmap`, `node_to_cpumask_map`,
  `__cpu_active_mask`, `cpu_sibling_map`, `cpus_share_cache`,
  `smp_call_function_*`. A container is one cpu; the right answer is a
  one-cpu `__per_cpu_offset[]` base (the headers already compile the
  absolute-address path via `lx_undef.h`), not a fake multi-cpu.
- scheduler: `sched_tick`, `account_process_tick`, `set_user_nice`,
  `set_cpus_allowed_ptr`, `kthread_*` worker API, `rcuwait_wake_up`,
  `wake_up_nohz_cpu`, `do_no_restart_syscall`. Today `lx_sched.c` runs each
  kthread as a real pthread; workqueue would be the first kernel core to
  depend on that scheduler thread model, so the model must be made explicit
  (runqueue, wakeups, `current`) before workqueue is imported.
- time/tick: `tick_*`, `tmigr_*` (timer migration), `ktime_get_update_offsets_now`,
  `timerqueue_*` (`lib/timerqueue.c`), `housekeeping_*`, `get_timespec64`.
  A container has no clock event device; the bottom layer must implement
  `tick_program_event`/`tick_setup_sched_timer` over the timer thread.
- softirq: `open_softirq`, `raise_softirq*`, `irq_work_queue_on`,
  `irq_work_tick`; `lx_work.c` already brackets timer callbacks with
  `lx_softirq_enter/exit`.
- sysctl: `proc_dointvec_minmax`, `register_sysctl_sz`, `sysctl_vals` -
  either import `kernel/sysctl.c` (big) or provide no-op `register_sysctl`
  and a small `proc_dointvec*`.
- printk deferred, `sscanf`, `param_ops_*`, `strncasecmp` (import
  `lib/vsprintf.c` built-in + `lib/ctype.c`, or shim).

### 6.4 driver core (+ firmware loader)

`drivers/base/*.c` needs `device_pm_*`/`dpm_sysfs_*` (drivers/base/power/*),
`sysfs_create_groups`/`sysfs_emit` (fs/sysfs), `devtmpfs_*` (drivers/base/
devtmpfs.c), `fwnode_*` (drivers/base/property.c / swnode), `klist_*`
(`lib/klist.c`, already imported where kobject is), `blocking_notifier_*`
(`kernel/notifier.c`, already imported), `async_schedule*` (`kernel/async.c`),
`devres_*` (`drivers/base/devres.c`, already imported), `kobject_uevent`
(`lib/kobject_uevent.c`, needs netlink).

The minimal viable driver-core subset is `driver.c` + `bus.c` + `class.c` +
`dd.c` + `attribute_container.c` **without** `core.c` (which is where sysfs,
device links, devtmpfs and PM concentrate). `driver.c/bus.c/class.c` compile
today; their own contract is mostly kobject/klist/sysfs groups. A staged plan
is to import `lib/klist.c`+`lib/kobject.c` (already there for i2chid), then
`drivers/base/driver.c`+`bus.c`, and keep `lx_device.c` as the sysfs/uevent
bottom layer until fs/sysfs is decided.

`firmware_loader/main.c` additionally wants credentials (`prepare_kernel_cred`
/`override_creds`/`__put_cred`), `init_task`, `names_cachep`,
`kernel_read_file_from_path_initns`, `wait_for_initramfs`,
`register_pm_notifier`/`register_reboot_notifier`/`register_syscore_ops`.
In the container the file comes from the broker; the credential and PM
notifier paths are inert. This is a good second driver-core target after
regmap because it is one file and the inert set is small.

### 6.5 sound/core and usb/core

Both compile unmodified against the pinned config (good sign), but they are
mostly character-device and DMA interfaces: `sound/core` needs ALSA file
operations, `snd_pcm_*`, DMA pages, procfs; `usb/core` needs usbfs, sysfs,
hcd message pipes. Neither is a one-session switch; wait until the driver
core and the bottom file/device layer exist.

## 7. Mapping: existing hand-written kimpl -> fate

Counts are global text symbols per object in the e1000e build (i2chid/iwlwifi
add crypto/acpi objects). "Bottom" means it stays as part of the fixed
emulation layer; "replaced" means the named upstream core takes it over.

| file | T | subsystem | fate |
|---|---:|---|---|
| `lx_pci.c` | 85 | PCI config, BAR grants, MSI | bottom (broker boundary) |
| `lx_misc.c` | 84 | printk/dev_*/panic/delay/random contours | bottom; split out string helpers as `lib/vsprintf.c` is imported |
| `lx_net.c` | 80 | skb core + netdev/NAPI + broker ring | skb half **replaced** by `net/core/skbuff.c`+`gso.c`+`tso.c`; netdev/NAPI/BQL/broker stay bottom |
| `lx_sync.c` | 59 | mutex/spinlock/rwsem/rtmutex/seqlock/completion | bottom (later optionally `kernel/locking/*`) |
| `lx_device.c` | 42 | device/kobject/kset/sysfs stubs | **replaced in stages** by driver core; sysfs/uevent stay bottom |
| `lx_time.c` | 31 | jiffies/udelay/timecounter/ktime | **replaced in stages** by `kernel/time/timer.c`; jiffies/tick base stays bottom |
| `lx_dma.c` | 29 | DMA mapping, page arena, `struct page` | bottom (broker) |
| `lx_bus.c` | 28 | bus/platform device registration | partly **replaced** by `drivers/base/bus.c`; platform/broker glue stays |
| `lx_mem.c` | 25 | kmalloc/kmem_cache/slab API | bottom |
| `lx_irqdomain.c` | 24 | irq domains | bottom now; `kernel/irq/irqdomain.c` later |
| `lx_work.c` | 23 | timer_list + workqueue on pthreads | **replaced** by `kernel/workqueue.c`+`kernel/time/timer.c` when the sched base exists |
| `lx_irq.c` | 23 | MSI/line IRQ through broker | bottom |
| `lx_sched.c` | 22 | kthreads/completions/runqueue on pthreads | bottom (this IS the thread base) |
| `lx_clk.c` | 20 | clk consumer API | bottom (driver API, not in kernel core here) |
| `lx_rcu.c` | 16 | RCU read-side, synchronize | bottom |
| `lx_pm.c` | 16 | runtime PM | bottom |
| `lx_genl.c` | 16 | generic netlink | bottom; `net/netlink/*.c` later |
| `lx_hrtimer.c` | 6 | hrtimers | **replaced** by `kernel/time/hrtimer.c` (stage 3c) for `HRT_UPCORE_FAMILIES`; still linked by the others |
| `lx_firmware.c` | 5 | request_firmware | **replaced** by `drivers/base/firmware_loader/main.c` |
| `lx_regmap.c` | 5 | regmap subset | **replaced by this session's stage** (see 9) |
| `lx_data.c` | 1+34 data | jiffies, masks, caches, wq pointers | bottom; grows with each imported core |

The target end state is not "zero hand code": the bottom layer above (PCI,
DMA pages, IRQ, broker ring, thread/scheduler, RCU/SRCU, clk, PM, sysfs
uevent) is expected to remain, perhaps 3-5k lines. Everything above it
(driver core, workqueue/timers, skb/stack helpers, regmap, firmware, sound,
usb) should be upstream.

## 8. Build integration recipe (learned)

1. Add the files to `CORELIB_<family>` (path relative to `$(LINUX)`).
   They land in `build/<family>/core/` and appear in the IMPORTED CORE column.
2. If upstream builds the file built-in (`obj-y` in its Makefile), add it to
   `BUILTIN_<family>` too. Symptom if forgotten: `redefinition of __inittest`
   or `early_param` parse errors.
3. If a file needs a config view that only a container can have (no debugfs,
   no per-cpu tracker), add a force-include header next to `lx_undef.h` and a
   dedicated rule. Do NOT change `kld/config/kld.config` for this: that moves
   struct layouts for every family.
4. If a core defines a symbol that a kimpl file also defines, filter that
   kimpl file out for the families importing the core (the existing
   crypto/acpi/drm filters are the pattern). Do not delete the kimpl file:
   other families may still link it, and the change stays small.
5. Missing functions: implement in `lx_emul/kimpl/` in KERNEL context (so the
   compiler checks prototypes). Data symbols go to `lx_data.c` or a typed
   provider, never to `gen_stubs.sh`.
6. No header dependency tracking: after changing a header or a force-include,
   delete the `.o` of every .cpp that uses it (here: every `build/<family>`
   `.o` outside `userprogs`). `make clean` is safe but slow.
7. Run `make driver=<f> census` before/after and record both numbers in
   the notes or the progress log below.

## 9. Staged plan and progress

Stage 0 - measurement tool and this document (done).
Stage 1 - `lib/maple_tree.c` + `drivers/base/regmap` for i2chid/i2chidsim,
with a host test (`driver=regmaptest`) (done 2026-11-28). Acceptance met:
e1000e/iwlwifi/i2chid build; i2chid census MISSING=0, STUBBED 40->39,
IMPORTED CORE 72->77; regmaptest 26/26 on Linux. i2chidsim cannot be built
here (its ACPI blob needs the owner's capture dir); unchanged from before.
Stage 2 - net skb/gso/tso into the net families, deleting the skb half of
`lx_net.c` (done 2026-11-28 for e1000e + iwlwifi). Acceptance met: iwlwifi
stubs 42->32, e1000e regression PASS, no new `[kld-warn]`; `driver=skbtest`
16/16 on Linux.
Stage 3 - workqueue + timer + hrtimer on an explicit one-cpu sched base;
delete `lx_work.c`/`lx_hrtimer.c` internals, keep `lx_sched.c`/`lx_time.c` as
the base. Needs a design note for `current`, runqueues and wakeups first.
**3a (timer_list) done 2026-11-28**: real `kernel/time/timer.c` +
`lib/timerqueue.c` in e1000e/i2chid/iwlwifi, hand timer half of `lx_work.c`
compiled out, new `lx_timerup.c` bottom layer (softirq vector, 1 kHz tick
thread, one-cpu tmigr), `driver=timertest` 10/10 on Linux, e1000e/two-NIC QEMU
regressions PASS.
**3b (workqueue) done 2026-11-28**: real `kernel/workqueue.c` + `lib/idr.c` in
e1000e/i2chid/iwlwifi, hand workqueue half of `lx_work.c` compiled out, new
`lx_wqbase.c` bottom layer (one-cpu topology/housekeeping, scheduler hooks,
inline smp/irq-work, BH softirq handlers, three-stage init), `driver=wqtest`
16/16 on Linux, e1000e/two-NIC QEMU regressions PASS.
**3c (hrtimer) done 2026-11-28**: real `kernel/time/hrtimer.c` in
e1000e/i2chid/iwlwifi (plus the host tests), built in the LOW-RES view via
`lx_undef_hrtimer.h` (no clock-event device -> no high-res, no oneshot tick;
the `tick_program_event`/`tick_init_highres`/`tick_check_oneshot_change`/
`tick_setup_sched_timer` cluster disappears instead of becoming no-op stubs).
The tick thread in `lx_timerup.c` calls the real `hrtimer_run_queues()` once per
jiffy, so hrtimers ride the same periodic tick as the wheel. New bottom layer
`lx_hrtimerup.c`: one-cpu `smp_call_function_single/many/_async` (inline
retrigger fan-out), `ktime_get_update_offsets_now` (monotonic = uptime, zero
offsets), `get_nohz_timer_target`, `get/put_timespec64` + 32-bit variants,
`do_no_restart_syscall`. `hrtimers_init()` is driven from `lx_timers_start()`
right after `init_timers()`, before the tick thread starts. Hand `lx_hrtimer.c`
filtered out for `HRT_UPCORE_FAMILIES`. `driver=hrtimertest` 15/15 on Linux,
e1000e/two-NIC QEMU regressions PASS. iwlwifi census 230/118 -> 227/121 (the 3
hrtimer symbols cfg80211's `net/wireless/core.c` uses become real).
Stage 3 (timer+workqueue+hrtimer) is now complete; the next import is the
netdevice core `net/core/dev.c` (stage 2's follow-up for the net families).
Stage 4 - driver core subset (klist/kobject -> driver.c/bus.c) then
firmware_loader. Stage 5 - sound/core and usb/core.
**4a (seq_file) done 2026-11-28**: real `fs/seq_file.c` +
`fs/d_path.c` + `lib/hexdump.c` in i2chid/i2chidsim/hidsim/tplogic (and a new
host test `seqtest`); the 27 seq_* abort stubs in i2chid and 8 in hidsim become
real. Also imported into iwlwifi/mt7921e/rtw89 (mt76's debugfs
show() callbacks need it); doing so required making the crypto shim's
`seq_printf` and `lx_fwbase.c`'s `names_cachep` weak, since the wifi families are
the first to link both sides of each pair. New bottom layer `lx_seqbase.c`: iov_iter copy, num_to_str, names_cachep
and the two dcache seqlocks. `fs/seq_file.c` has no initcall; its
`seq_file_init()` (the seq_file slab cache) is driven from `lx_corelib_init()`,
as `radix_tree_init()`/`skb_init()` already are. Note the netdevice core is
bigger than the raw 87-symbol probe suggests (it pulls netns/qdisc/netfilter/
XDP/bpf because x86_64_defconfig enables them); see 13.2. Details in 13.
**4b (firmware loader) done 2026-11-28**: the unmodified
`drivers/base/firmware_loader/main.c` replaces the hand-written `lx_firmware.c`
in iwlwifi/mt7921e/rtw89 (`FW_LOADER_FAMILIES`, `FW_LOADER_SRCS`). Built-in, in
the container view `lx_undef_fw.h` (no `CONFIG_FW_CACHE`/decompressors/PM/
reboot/syscore). New bottom layer `lx_fwbase.c`: the one file read
(`kernel_read_file_from_path_initns`, vmalloc contract), `names_cachep`, inert
creds/`init_task`, `firmware_is_builtin`=false, reboot-notifier no-ops,
`wait_for_initramfs`, `param_ops_string`. New host test `driver=fwtest` 16/16
(the real loader's fw_path search, -ENOENT, ".." -EINVAL, nowait worker). Census
iwlwifi 229/121/29 -> 225/125/29, mt7921e 243/41/70 -> 240/44/70, rtw89
240/38/48 -> 237/41/48 (impl/core/stub, MISSING 0). Still open for stage 4: the
driver-core subset (`lib/klist.c`+`lib/kobject.c` are already there; then
`drivers/base/driver.c`+`bus.c` without `core.c`). That is NOT a drop-in: those
files define driver_register/bus_register/class_register and their unregisters,
which `lx_bus.c`/`lx_device.c`/`lx_aux_providers.c` hand-implement today, so the
hand copies have to be filtered per family first; a raw probe of
driver.c+bus.c+class.c in i2chid is 20 MISSING.

Progress log:

## 10. Risks and open questions

- Secondary closure: direct MISSING counts are lower bounds. A core that
  compiles can still pull a config decision (e.g. hrtimer pulls tick, which
  pulls clock events). Measure after each import.
- One-cpu assumption: timers/workqueue/driver core all ask per-cpu questions.
  The container is one cpu; the shim must present that explicitly rather
  than fake masks. This is the biggest design item for stage 3.
- sysfs/devtmpfs/debugfs: the driver core expects them. Either implement a
  read-only sysfs subset or keep the hand device layer and import only
  driver.c/bus.c. Do not import fs/sysfs casually.
- Initcall order: an imported core may register initcalls that a real kernel
  runs at a specific stage (`postcore_initcall`, `late_initcall`). The
  container runs `init_module` only; `BUILTIN_*` + `lx_initcall` sections
  exist but are only used by the drm family. Imported cores must either have
  no initcall or their initcall must be driven explicitly.
- Licensing: vendored tree and cores are GPL-2.0 (see `third_party/.../COPYING`
  and `THIRD_PARTY_NOTICES.md`); the container is a separate process, the
  same posture as rump kernels/DDE-Linux.

## 11. Reproduction

```
cd kld
make -j6 driver=e1000e census LINUX=$HOME/kw/linuxsrc/linux-6.12.99
LINUX=$HOME/kw/linuxsrc/linux-6.12.99 bash tools/core_probe.sh \
    e1000e net/core/skbuff.c net/core/gso.c net/core/tso.c net/core/hotdata.c
PROBE_BUILTIN=1 LINUX=... bash tools/core_probe.sh e1000e drivers/base/core.c
```

The configured tree in this container is `$HOME/kw/linuxsrc/linux-6.12.99`;
`tools/fetch_linux.sh` can rebuild/vendor one elsewhere. `build/kgen` already
matches `kld/config/kld.config` (`source.sha256`), so no reconfigure is needed
unless the config changes.

## 12. Stage 3 design: the one-cpu scheduler/time base

Stage 3 is the architectural prize and the blocker for timer/workqueue,
driver-core and sound/usb. This section is the design note the staged plan
(9) says must exist first. All numbers are `tools/core_probe.sh` in this
worktree against e1000e (a family without `CORELIB_STORE`; i2chid/iwlwifi have
`lib/idr.c`, which resolves the ida/idr block and lowers the count, noted
below). The probe list is reproducible:

```
PROBE_BUILTIN=1 LINUX=... bash tools/core_probe.sh e1000e kernel/workqueue.c
PROBE_BUILTIN=1 LINUX=... bash tools/core_probe.sh e1000e kernel/time/timer.c lib/timerqueue.c
PROBE_BUILTIN=1 LINUX=... bash tools/core_probe.sh e1000e kernel/time/hrtimer.c
```

Measured direct MISSING:

| file(s) | MISSING | resolved by family |
|---|---:|---:|
| `kernel/time/timer.c` + `lib/timerqueue.c` | 23 | 34 |
| `kernel/workqueue.c` | 50 (41 in i2chid, 43 in iwlwifi) | 68 |
| `kernel/time/hrtimer.c` | 28 | 23 |

### 12.1 The `current` problem (decide before touching anything)

`lx_sched.c` already runs every kthread as a real pthread with a per-thread
`struct lx_task` (a real, zeroed `struct task_struct` first). But the kernel
headers' `current` reads `pcpu_hot.current_task` through `%gs`, and `%gs` base
is 0 in a Kurono ring-3 process, so `current` is ONE shared dummy
(`lx_data.c`). The shim uses `lx_current()` (per-thread `__thread`) instead;
inline header code writing `current->__state` scribbles on the dummy.

`timer.c`, `workqueue.c` and `hrtimer.c` all use `current` for real
(`set_current_state`, `current_work()`, `current->flags`/`->pid`,
`wake_up_process(current)`). The decision for stage 3 is therefore:

> **make `current` per-thread for every TU that links a scheduler/time core,
> via a force-include that `#define`s `current` to `lx_current_task()`.**
> `lx_current_task()` returns `&lx_current()->ts`, lazily creating the
> `lx_task` for a thread the shim did not start. This is the same override
> style as `lx_undef.h`, adds no per-cpu fake, and makes `%gs` irrelevant.

Consequences to implement with it: `preempt_count` must be per-thread
(`lx_preempt.c` today is a single counter), `__preempt_count_add/sub` and the
`__SCK__preempt_schedule`/`__SCK__cond_resched` static-call keys must exist,
and `set_current_state`/`schedule` must operate on the real per-thread task
(lx_task_park/wake already model "one runnable per thread"; `schedule()` for a
park must be a no-op for a kthread that is itself the only runnable context).

### 12.2 The shared bottom-layer clusters (the whole contract, grouped)

Across the three probes the missing symbols fall into a small number of
clusters; implementing a cluster once serves all three:

1. **one-cpu cpumask and node/topology**: `__cpu_active_mask`, `cpu_bit_bitmap`,
   `cpu_sibling_map`, `node_to_cpumask_map`, `nr_node_ids`, `cpumask_any_and_distribute`,
   `cpus_share_cache`, `cpus_read_lock/unlock`,
   `housekeeping_any_cpu/cpumask/enabled/test_cpu`. A container is one cpu and one node, so
   a static one-bit mask and a no-op `cpus_read_lock` are enough. No SMP graph is invented.
   (The same approach as `lx_undata.c`'s `nr_cpu_ids`.)
2. **softirq**: `open_softirq`, `raise_softirq`, `raise_softirq_irqoff`, `irq_work_tick`,
   `irq_work_queue_on`. `lx_work.c` already brackets timer callbacks with
   `lx_softirq_enter/exit`. This cluster is a vector table run inline from the timer thread,
   plus the irq-work list.
3. **kthread worker API**: `kthread_create_worker`, `kthread_queue_work`,
   `kthread_flush_worker`, `kthread_cancel_work_sync`, `kthread_bind_mask`,
   `kthread_set_per_cpu`, `kthread_data`, `kthread_probe_data`, `kthread_stop_put`.
   **Most of these already exist in `lx_drm_kapi.c`**, but only the drm families link that
   file. Move them to a common `kimpl` file first. This is a pure relocation, and it also
   removes about 8 drm-only symbols from the net families' work queue.
4. **timer_list entry points**: `add_timer_on`, `add_timer_global`. `lx_work.c` owns
   `mod_timer` and `timer_delete*`. These two are thin wrappers over the same timer thread
   (one cpu, so `_on` ignores the cpu).
5. **scheduler hooks**: `set_user_nice`, `set_cpus_allowed_ptr`, `sched_tick`,
   `account_process_tick`, `rcuwait_wake_up`, `finish_rcuwait`, `wake_up_nohz_cpu`,
   `do_no_restart_syscall`. With one thread per kthread, most of them are no-ops or a futex
   wake. None of them needs a real runqueue priority.
6. **tick, clock event and timer migration**: `tick_program_event`,
   `tick_setup_sched_timer`, `tick_check_oneshot_change`, `tick_init_highres`,
   `tick_nohz_active`, `hrtimer_get_next_event`, `hrtimer_run_queues`,
   `ktime_get_update_offsets_now`, and all `tmigr_*`. A container has no clock-event device.
   The bottom layer must drive expiry from the existing timer thread. `tick_program_event`
   becomes "set the next hrtimer wake", and `tmigr_*` are the single-cpu no-ops upstream
   uses when timer migration is off.
7. **text and lib helpers**: `sscanf`, `strncasecmp`, `bitmap_parse`, `bitmap_parselist`,
   `param_ops_ulong`, `kstrtobool`, `get/put_timespec64`, `get/put_old_timespec32`,
   `num_to_str`. Small shims: `sscanf` over the existing `vsnprintf`, or import
   `lib/ctype.c` and `lib/bitmap.c` where they are absent.
8. **sysctl, printk and uevent**: `proc_dointvec_minmax`, `register_sysctl_sz`,
   `sysctl_vals` (already a data provider in `lx_drm_kapi.c`),
   `__printk_deferred_enter/exit`, `kobject_uevent`, `subsys_virtual_register`. Either a
   small `register_sysctl` no-op plus a real `proc_dointvec_minmax` over the shim's `/proc`
   writer, or import `kernel/sysctl.c`. That file is big, so do it only if a driver reads a
   sysctl value.

### 12.3 The staged path (each step independently buildable and testable)

- **3a, timer_list first. Done.** Moved the kthread worker API to `lx_kworker.c`, which also
  resolves that part of the 3b contract for every family. Implemented the softirq vector and
  the tick in `lx_timerup.c`. Imported `lib/timerqueue.c` and `kernel/time/timer.c` into
  e1000e, i2chid and iwlwifi. Deleted the timer_list half of `lx_work.c`, plus the
  conflicting `msleep` and `schedule_timeout` shims, under `-DKLD_TIMER_UPSTREAM`. Two
  decisions shaped the code:
  1. `current` is per-thread only for the timer.c translation unit, through the include dir
     `lx_emul/shim-timer` (an `<asm/current.h>` that `include_next`s the real header and
     redefines `current` to `lx_current_task()`). Drivers keep the shared dummy, so drm's
     `task_tgid(current)` path is untouched.
  2. There is no clock-event device, and timer.c has no "new earliest timer" wake hook that
     works with `tick_nohz_active == 0`. So the tick is a plain periodic one at HZ=1000 in
     `lx_timerup.c`: advance jiffies, raise TIMER_SOFTIRQ, drain the softirq vector, sleep
     1 ms. This is the periodic tick model the wheel is written for, so timers may run up to
     one jiffy late.
     **3d (adaptive/tickless tick) is deliberately deferred.** Sleeping until
     `get_next_timer_interrupt()` is not safe on its own. A timer added while the tick thread
     sleeps must wake it, and in this low-res build (no CONFIG_HIGH_RES_TIMERS)
     `hrtimer_reprogram()` only notifies through `tick_program_event` in high-res mode. The
     wheel has a partial hook (`trigger_dyntick_cpu` to `wake_up_nohz_cpu`, once
     `base->is_idle` and `is_timers_nohz_active()`), but hrtimers have none. A correct version
     needs the tick, nohz and clock-event core on top of a real clock device, which is a stage
     of its own. Until then, a 1 ms periodic wake is the low-resolution model.
  Test: `driver=timertest` 10/10 on Linux (oneshot, delete_sync including a cancelled timer
  that does not fire, rearm earlier, add_timer_on and add_timer_global, msleep and
  usleep_range never early, jiffies advancing). `regress_timer.sh` PASS. Both e1000e QEMU
  regressions PASS. mt7921e, rtw89, i2chidsim and the test families that reuse the i2chid
  and iwlwifi core lists stay on the hand timer on purpose, since they are not in
  `TIMER_UPCORE_FAMILIES`.
- **3b, workqueue.** Import `kernel/workqueue.c` on top of 3a. The remaining contract is
  clusters 2, 5, 7 and 8. Delete the workqueue half of `lx_work.c`. Test: `schedule_work`,
  `queue_delayed_work` and `flush_work` through the real core on the host, then the net
  regression (drivers use `system_wq`).
- **3c, hrtimer and tick.** Import `kernel/time/hrtimer.c`. The clock-event bottom layer
  (cluster 6) is the new work. Delete `lx_hrtimer.c`. Test: a host `hrtimer_start` and
  `hrtimer_cancel` cycle, and the e1000e and net regressions.

Do not start 3b before 3a: `workqueue.c` calls `add_timer_on`/`add_timer_global`
and the kthread worker API, and 3a produces both.

## 13. Stage 4a: the real seq_file helper library

`fs/seq_file.c` is what input-core (`/proc/bus/input/devices`, plus the
`/proc/bus/input/handlers` variant) and `drivers/hid/hid-debug.c` calls for
their show() callbacks: `seq_printf` (8 references in i2chid), `seq_write` (7),
`seq_putc` (5), `single_open` (4), `seq_open`/`seq_open_private`,
`seq_list_start`/`seq_list_next`, `__seq_puts`. They were generated abort
stubs: never hit because lx_proc.c hands back a dummy proc entry, but not real.

Imported (unmodified) for `SEQ_UPCORE_FAMILIES` (i2chid, i2chidsim, hidsim,
tplogic, seqtest):

| file | role |
|---|---|
| `fs/seq_file.c` | seq_open/read/lseek/release, single_open, every seq_printf/put/write/list helper |
| `fs/d_path.c` | `d_path`/`__d_path`/`dentry_path` used by seq_path/seq_dentry |
| `lib/hexdump.c` | `hex_dump_to_buffer` used by seq_hex_dump (plus bin2hex/hex2bin/hex_to_bin) |

Why not the whole dependency tree: `fs/seq_file.c` alone has only 7 direct
MISSING; importing `lib/iov_iter.c` (page pinning/`copy_mc`/fault-in) or
`lib/vsprintf.c` (`sprint_symbol`, rng) to satisfy two helpers each would drag
20+ symbols for no driver-facing gain. The bottom layer is one new file:

`lx_emul/kimpl/lx_seqbase.c`:
- `iov_iter_init` + `_copy_to_iter`: the real iterator walk (ITER_IOVEC/UBUF/
  KVEC) with the innermost copy going through the shim's `copy_to_user`, which
  is the correct semantic in a container that has no address-space boundary.
- `num_to_str`: decimal helper with the vsprintf contract (right-aligned width);
  reimplemented instead of importing vsprintf.c.
- `rename_lock`, `mount_lock`: the two global seqlocks fs/d_path.c's parent walk
  reads; zero-initialised (nothing renames or mounts in the container).
- `names_cachep`: fs.h's `__getname()` cache, created by `lx_seqbase_init()`.
- `seq_file_init()` is not an initcall (a plain `void __init` called from
  vfs_caches_init()); `lx_corelib_init()` now calls it, after lx_seqbase_init().

`lib/hexdump.c` deliberately collides with two shim symbols the container wants
to keep: `hex_asc`/`hex_asc_upper` (lx_data.c, read by every `hex_byte_pack`)
and `print_hex_dump` (lx_misc.c's logger, which emits through the container
log). Its Makefile rule renames just those three inside that one TU
(`SEQ_HEXDUMP_DEFS`), so the rest of the file is upstream's code.

Tests: `driver=seqtest` (tests/seqtest.c, `tests/regress_seq.sh`) 13/13 on a plain Linux
host: three-record iteration through seq_open and seq_read, EOF, seq_lseek rewind,
seq_release; single_open and the non-printf writers (`seq_puts`, `seq_putc`, `seq_write`,
`seq_put_decimal_ull`, which exercises num_to_str); `seq_hex_dump` (which exercises
hex_dump_to_buffer). i2chid's host `--kld-ids` run completes its whole init (pinctrl,
i2c-hid, input), so the new `lx_seqbase_init()` and `seq_file_init()` calls run in a real
container. `tests/regress_i2chid_none.sh` also PASSES in QEMU: the i2chid container runs
every ordered init step with rc=0, trips no `[kld-stub]` or LX_UNIMPL, and exits cleanly.
`regress_e1000e.sh` and `regress_two_nic.sh` also pass. They do not link this core, so they
show that the shared `lx_corelib_init()` edit does nothing there.

A soft irq keeps `handle == -1` and has no doorbell page at all. The N1b trace read in
`lx_irq_thread` was unconditional, so the first hidsim soft irq faulted there with cr2
0x100000BFC. That address is the page base before the page's start, since
`3072 + 4*(unsigned)-1` lands one page early. The read is now gated on
`lx_doorbell && q->handle >= 0`, which means exactly "this is a real broker vector". Without
that gate the same cr2 and rc=139 come back. `REGRESS hidsim: PASS` 7/7.

Nothing opens those /proc files in the container yet. The change moves the census numbers
and covers the day the container gets a real procfs. It changes no behaviour today.

### 13.1 Why apitest is not in `SEQ_UPCORE_FAMILIES`

apitest links the crypto shim (`CRYPTOLIB_apitest`), and `lx_crypto_shim.c`
already defines `seq_printf` as the placeholder for crypto's `/proc/crypto`.
Both files defining it would be a link error; the Makefile filters the crypto
shim out for SEQ families and leaves apitest on its own path. Its host baseline
is unchanged (77/78, only firmware_pnvm).

### 13.2 Why `net/core/dev.c` is not this stage

A first probe counted 121 direct MISSING symbols. In the current tree it is 87 for e1000e,
but that number misleads. `x86_64_defconfig` turns on NET_NS, NET_SCHED, NETFILTER,
INET/IPV6, BPF_SYSCALL and XDP, so `dev.c` pulls in the netns and pernet cluster, qdisc
(`__qdisc_run`, `sch_direct_xmit`), `nf_hook_slow`, `ip_rcv` and `ipv6_rcv`, rtnetlink and
XDP. Undefining those just for that translation unit is not an option. CONFIG_NET_NS
changes the layout of `struct net_device`, so the driver units would disagree. A proper
import needs a stage of its own, either a minimal container network config or the real
net/sched and net/core companions. Stage 4a took the smaller real-core win instead.

# end
