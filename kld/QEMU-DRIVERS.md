# KLD drivers tested against QEMU's emulated hardware

QEMU emulates real PCI devices that upstream Linux already has drivers for. That makes
them the cheapest place to check that the KLD shim is good enough for an unmodified
driver to do its job. Each driver below runs its *unmodified* upstream source in a KLD
container on Kurono and moves real packets between Kurono's TCP/IP stack and the QEMU
user-mode network.

## One-flag boot test

`kurono.kldtest=<family>` gives a whole end-to-end test from one boot flag:

1. `KldAuto::BootInitTest(<family>)` maps the family to its QEMU PCI id and
   builds the same synthetic `kurono.kld.take=<vvvv:dddd>` a normal boot would
   use, so the native NIC stands down and the auto matcher hands the device to a
   container.
2. The container loads the upstream driver, probes the device, brings the link
   up and attaches Kurono's `eth0` to it.
3. A kernel runner (`kldtest_runner_entry`, `src/kernel/kurono_kernel.cpp`)
   waits for DHCP, then fetches `http://10.0.2.2:<port>/hello.txt` through the
   driver and prints `[kldtest] <family> PASS (attached=.. up=.. tx=.. rx=..)`.
   PASS needs the real body (`hello from kurono`), so both RX and TX and the
   whole TCP stack had to work.

Without an IOMMU in the machine a container gets no device: add
`-device intel-iommu,caching-mode=on` or, with an AMD cpu model
(`-cpu EPYC,vendor=AuthenticAMD`), `-device amd-iommu,intremap=on,xtsup=on` (both
q35 only), or boot with `kurono.kld.iommu=0`.

Requires `kurono.sched=2` (a ring-3 container otherwise owns the bsp and the
cooperative runner never runs). The host HTTP server is the one `smoke.sh`-style
rigs start (`python3 -m http.server <port>` serving `hello.txt`); the port is
`kurono.kldbench.port=N`.

```sh
# host side
mkdir -p http && echo "hello from kurono" > http/hello.txt
( cd http && python3 -m http.server 8108 --bind 0.0.0.0 ) &

# guest: one NIC of the family under test, then the kldtest flag
qemu-system-x86_64 ... -netdev user,id=n0 -device e1000,netdev=n0 \
  ... grub "kurono.kldtest=e1000 kurono.sched=2 kurono.kldbench.port=8108"
```

`notes/kld/kldqemu.sh TAG SECS "flags" "nic args" [port]` wraps exactly
that (VM flock like `smoke.sh`, a private copy of the test disk, kills only its
own qemu).

## Families

### e1000e  (QEMU `-device e1000e`, PCI 8086:10d3) - PASS, reliable

- Boot: `kurono.kldtest=e1000e kurono.sched=2 kurono.kldbench.port=8099`,
  `-device e1000e,netdev=n0`.
- Result: `[kldtest] e1000e PASS (attached=1 up=1 tx=9 rx=7)` at ~4.5 s guest time.
  DHCP lease bound, SYN/SYN-ACK/ACK, one HTTP GET, 0 TCP retransmits. The
  `kurono.kld.bench=1` gate also passes: `[kldbench] ready: first http GET ok after
  1008 ms (35 body bytes)`.
- Container: 115-entry id_table, MSI-X (3 vectors, table programmed by the broker),
  2 MiB BAR0 + 2 MiB BAR1 + 16 KiB BAR3.

### rtl8139  (QEMU `-device rtl8139`, PCI 10ec:8139) - PASS, reliable

- Boot: `kurono.kldtest=rtl8139 kurono.sched=2 kurono.kldbench.port=8099`,
  `-device rtl8139,netdev=n0`.
- Result: `[kldtest] rtl8139 PASS (attached=1 up=1 tx=12 rx=9)`. DHCP, TCP
  (received a 244-byte reply), 0 TCP retransmits.
- QEMU's model reports revision 0x20, i.e. an 8139C+, so the matching upstream
  driver is `8139cp.c` (8139too refuses rev 0x20). One source file; the family
  needs an explicit `DRVSRCS_rtl8139` list because its directory holds many
  unrelated drivers.
- Shims this family needed: `skb_copy_and_csum_dev` (every tx frame),
  `in/out` helpers via `ioread*/iowrite*`, and `dev_addr_init`/`dev_mc_init`/
  `dev_uc_init` list heads in `alloc_netdev_mqs` (`8139cp`'s `set_rx_mode`
  walks `dev->mc`; a zeroed list head faulted).

### igb  (QEMU `-device igb`, PCI 8086:10c9, the 82576) - PASS

- Boot: `kurono.kldtest=igb kurono.sched=2 kurono.kldbench.port=8099`,
  `-device igb,netdev=n0`.
- Result: `[kldtest] igb PASS (attached=1 up=1 tx=146 rx=117)`. DHCP lease bound,
  TCP handshake through the driver, the HTTP body arrived. The boot used the
  full 35-entry igb id table; the broker granted the device, mapped BAR0/1/3,
  and programmed its MSI-X table (3 vectors).
- QEMU's model is the 82576, id 8086:10c9, which the upstream igb driver binds.
  igb is a separate directory from e1000e; it needs the mii/bitrev/ethernet
  cores like the other intel nics (`CORELIB_igb`).
- Shims this family needed (beyond the other nics):
  - `kld/lx_emul/kimpl/lx_xdp.c` (new): the XDP rx-queue-info helpers igb calls
    while it configures its rings - `__xdp_rxq_info_reg`,
    `xdp_rxq_info_is_reg`, `xdp_rxq_info_unreg`,
    `xdp_rxq_info_unreg_mem_model`, `xdp_rxq_info_reg_mem_model` - written to
    net/core/xdp.c's own state machine (that file is not linked; it pulls the
    bpf/page_pool stack). Also `xdp_return_frame`, `xdp_do_redirect`,
    `xdp_do_flush`, `xdp_master_redirect`,
    `xdp_features_set/clear_redirect_target`, `xdp_warn`. Without it the driver
    aborted on the first `xdp_rxq_info_is_reg` inside ndo_open.
  - `lx_net.c`: `alloc_netdev_mqs` now allocates and registers the
    `netdev_rx_queue` array (`dev->_rx`, `num_rx_queues`,
    `real_num_rx_queues`, one `xdp_rxq_info` per queue) as upstream
    `netif_alloc_rx_queues` does, and `free_netdev` unregisters them.
    `netif_set_real_num_tx_queues` / `netif_set_real_num_rx_queues` are real
    (range-check + field update) instead of aborting; igb's ndo_open calls the
    rx one. A zero-count `_rx` array had also made the driver's queue setup
    fail.
- Cost: the boot took ~92 s with two control retransmits (the same
  first-data-segment loss e1000 shows; the receive-ring page-fragment path is
  shared by those two, while e1000e/rtl8139 copy and do not lose it).

### e1000  (QEMU `-device e1000`, PCI 8086:100e, the 82540EM) - PASS, ~2/3 boots

- Boot: `kurono.kldtest=e1000 kurono.sched=2 kurono.kldbench.port=<n>`,
  `-device e1000,netdev=n0`.
- Result when it works: `[kldtest] e1000 PASS (attached=1 up=1 tx=43 rx=36)`.
  DHCP lease, TCP handshake, and the HTTP body arrives through the driver's
  receive ring (`napi_build_skb` over a netdev page fragment).
- Open: the *first* TCP data segment sent after an idle period is sometimes
  lost; the run then retransmits it (RTO 1/2/4 s) and either recovers on a
  later segment/connection (PASS) or blows the retransmit budget and the single
  `curl` never returns (FAIL). Same shim xmit path that e1000e and rtl8139 use
  with 0 retransmits, so this is e1000-receive-ring/TX-refill specific, not the
  stack. To make the boot test repeatable the runner needs to bound each `curl`
  call (the stack's per-segment retransmit budget can otherwise eat the whole
  attempt) and/or retry the connection.
- Shims this family needed (beyond e1000e's): the whole RX page-fragment path
  - `__netdev_alloc_frag_align`, `napi_build_skb`, `page_frag_free`,
  `napi_consume_skb` - plus the PCI power/MWI/iomap helpers
  (`pci_set_power_state`, `pci_set_mwi`, `pci_clear_mwi`, `pci_ioremap_bar`,
  `pcix_get_mmrbc`, `pcix_set_mmrbc`, `pci_wake_from_d3`).

### sndhda  (QEMU `-device intel-hda -device hda-duplex`, PCI 8086:2668) - PASS

The first non-network family: the unmodified Linux ALSA core plus
`snd-hda-intel` and the generic + Realtek + HDMI HDA codec drivers, playing a
real tone (and, with `kurono.kld.audio=1`, becoming Kurono's AudioServer
backend - see `kld/SNDHDA-LAPTOP.md` for the laptop run and the notes
for the task-2 proof).

- Boot: `kurono.kldtest=sndhda kurono.sched=2` with
  `-device intel-hda -device hda-duplex,audiodev=a0`
  `-audiodev wav,id=a0,path=sndhda.wav`.
- Result: the container reports `[kld-sndhda] PASS rate=48000 fmt=2 frames=8192 periods=8`
  (written to `/system/tmp/sndhda.result`, which the runner prints as
  `[kldtest] sndhda PASS`). The host wav has ~30 s of audio, RMS ~17900.
  `kld/tools/wavcheck.py` finds **440 Hz** (spectral peak) with **no short
  zero-crossing periods**: the tone is continuous, not a 21 ms loop.
- The bridge boot (`kurono.kldtest=sndhda kurono.kld.audio=1 kurono.sched=2`, same qemu
  args) reports `[kld-sndhda] PASS BRIDGE ... submitted= played= drained= drops=0`,
  `[kldaud] mixer followed the container's PCM`, and the same clean 3 s tone in the wav.
  The mixer reaches the kld backend through `KldAudio::FollowEntry`. Kld does not claim
  readiness at boot. With the flag on but no container, kld is skipped and the native
  backend (hda on this rig) becomes active, which is also what the laptop gets if the
  container never starts.
- Container: `sound/core/*` + `sound/hda/*` + `sound/pci/hda/{hda_intel, hda_codec,
  hda_bind, hda_jack, hda_auto_parser, hda_sysfs, hda_controller, hda_generic,
  patch_hdmi, hda_eld, patch_realtek}.c` on the real regmap core. The 149-entry PCI id
  table is the upstream one, including ARL 8086:7728. `snd_intel_dsp_driver_probe`
  answers LEGACY, because a container enumerates no ACPI NHLT or DSP.
  `patch_realtek.c` is compiled explicitly, not through `CONFIG_SND_HDA_CODEC_REALTEK`,
  because that symbol selects SND_HDA_GENERIC_LEDS and would drag LEDS_CLASS and
  NEW_LEDS into the config that the base `kld.config` keeps out. The driver source does
  not depend on it.
- The initialisers run in kernel order (alsa_sound_init, hda_bus_init, pcm, codec
  drivers). The PCI probe is deferred until all codec drivers are registered, so the
  controller's codec probe can bind them. The log line `codec drivers registered=3` is
  the count on the hda bus.
- The PCM is configured as 8 x 1024 frames at 48 kHz (see `kld/SNDHDA-LAPTOP.md`). With
  the minimum buffer, `hw_params_choose` picks one 1024-frame period, the BDL wraps
  every 21 ms, and a continuous writer loses ~1.4 ms at each wrap. 8192 frames removes
  that, as an A/B comparison on the wav shows.
- The tone needs the codec unmuted (a kernel client has no alsa-lib mixer) and
  `stop_threshold` at the maximum. Otherwise the core stops the stream when the ring
  empties, even though the controller loops the BDL in hardware. The unmute pass skips
  `Mic`/`Capture`/`Beep`/`Loopback` controls on purpose (a real ALC would otherwise loop
  the microphone to the output at full gain), and logs every control it changes.
- The Realtek driver's companion-amp fixups (TAS2781/CS35L41 on I2C/SPI) are declined in
  `lx_sndbase.c` (`hda_component_manager_init` returns -ENODEV), as are its mute-LED
  fixups. The codec itself still initialises.
- Shims this family needed (all real, no abort stubs on the path): the `iov_iter` kvec
  copy (`lx_iov.c`), the pcm opener's pid helpers (`lx_pid.c`), `alloc_pages_exact` for
  the runtime status/control pages, `dma_can_mmap`, `clocks_calc_mult_shift`, `strlcat`,
  plus the hdaudio bus probe fallback and `device_attach` in `lx_bus.c`.
- **The wav must be finalised**: `kill -9` (what `smoke.sh` uses) loses the wav
  backend's buffer. Stop qemu with SIGTERM, then run `kld/tools/wavcheck.py sndhda.wav`.
  It exits 0 only for a non-silent ~440 Hz capture.

## Broker changes these needed

- **I/O BAR size decode** (`bar_size`, `src/kernel/kld_broker.cpp`): an I/O
  BAR decodes 16 bits; the old 64-bit mask called a 0x40-byte BAR
  `0xffffffff00004000` and the grant was refused as outside the port space.
  Now the size is the lowest set bit of the 16-bit address field (Linux's rule).
- **Ring-3 port I/O** (`grant_record_io` + the `#GP` handler in
  `src/hal/hal.cpp`): some drivers issue `in`/`out` on their device even with
  memory-mapped registers (e1000's 82542 reset). Ring 3 may not, so the `#GP`
  handler decodes the instruction and forwards it to the broker, which allows
  only ports inside an I/O BAR of a device granted to that address space. This
  is a safety net; the 82540EM path here is memory mapped.

### virtio-net  (QEMU modern-only + IOMMU, PCI 1af4:1041) - PASS

- Boot: `kurono.kldtest=virtio_net kurono.sched=2 kurono.kldbench.port=8099`,
  **`-device virtio-net-pci,netdev=nv,disable-legacy=on,iommu_platform=on`**.
- Result: `[kldtest] virtio_net PASS (attached=1 up=1 tx=60 rx=45)`. The DHCP lease
  is bound (10.0.2.15), the SYN, SYN-ACK and ACK go through, and the HTTP body
  comes back through the driver. A couple of control retransmits show up, the same
  first-data-segment loss that e1000 and igb show.
- The device must be modern and have an IOMMU. Then QEMU offers
  `VIRTIO_F_ACCESS_PLATFORM`, `virtio_ring` takes the DMA-API path and
  `dma_map_page` bounce-maps every tx and rx buffer (the shim already does this for
  e1000e). A transitional QEMU virtio-net, the bare `-device virtio-net-pci`, does
  not offer that feature. `virtio_ring` then uses its non-DMA path and builds the
  descriptors from `sg_phys()` of the kmalloc'd TX skb head, a container address
  with no bus address the device can reach. With the transitional device the ring
  never moves (`tx frames 1`, DQL `completed 0`, `rx 0`), even with
  `virt_to_phys` and `page_to_phys` remapped. The same rule holds on bare metal:
  a virtio-net that does not advertise ACCESS_PLATFORM cannot work through KLD.
- Container: virtio.c, virtio_ring.c, virtio_anchor.c, the modern and legacy PCI
  transport and virtio_net.c, three module entries in one container. The test
  harness runs bus, pci and net in initcall order. The MSI-X table page is granted
  by the broker, with line irq 11 as the fallback. Shims this family needed, beyond
  the NICs:
  - `skb_to_sgvec` (+ `build_skb`, `skb_coalesce_rx_frag`, `skb_partial_csum_set`)
    in the hand skb core (`lx_net.c`, the `!KLD_SKB_UPSTREAM` half).
  - `alloc_pages_exact`/`free_pages_exact`, `skb_page_frag_refill`, `lx_phys_bus`
    (arena VA to broker bus address).
  - `asm/io.h`: `KLD_PHYS_BUS` remaps `virt_to_phys`/`page_to_phys` through
    `lx_phys_bus` (only this family sets `-DKLD_PHYS_BUS`).
  - cpuhp multi-instance add/remove (lx_misc.c), cpus_read_lock + cpumask_next_wrap
    (lx_corehelpers.c), `__netif_set_xps_queue` (lx_net.c).
  - `lx_pci`: `pci_find_next_capability` walks from the entry's next pointer. The
    pci_dev vendor and device are read from config space, because the wildcard id
    made vp_modern_probe answer -ENODEV and take the legacy path.
  - Makefile: `FAMCFLAGS_virtio_net := -DKLD_PHYS_BUS`, link lib/idr/xarray/radix.

### virtio-blk  (QEMU modern-only + IOMMU, PCI 1af4:1042) - PASS (container), not a host /dev yet

- Boot: `kurono.kldtest=virtio_blk kurono.sched=2`, **`-device
  virtio-blk-pci,drive=vb0,disable-legacy=on,iommu_platform=on`** backed by a
  1 MiB image whose sector 0 is `"KLDBLK01"` then `(i*7+3)&0xFF`. Run it with
  `bash notes/kld/runvblk.sh TAG 120` (it makes the image and relinks the
  kernel with the container embedded).
- Result:
  ```
  [kldtest] virtio_blk disk=vda capacity_sectors=2048
  [kldtest] virtio_blk PASS (sector0=4b4c44424c4b3031 bytes=512 match)
  ```
  The device is class 01 (storage), so it is only taken on an explicit
  `take=1af4:1042`; the probe then reaches `device_add_disk` and the boot test
  submits one real 512-byte READ through the container's own block core
  (bio -> blk_mq -> virtblk_queue_rq -> device DMA -> vq completion -> bio_endio)
  and compares all 512 bytes. The DMA/IOMMU bounce path and the completion IRQ
  are the same ones virtio-net exercises.
- Container: virtio.c + virtio_ring.c + virtio_anchor.c + the modern/legacy PCI
  transport + virtio_blk.c + **the real blk-mq block core** (`BLOCKCORE_SRCS`:
  bio, blk-core, blk-mq(+tag/sched/sysfs), elevator, settings, merge, flush,
  stat, timeout, lib, cpumap, genhd, disk-events, blk-sysfs, blk-ia-ranges,
  blk-mq-virtio). The block core is obj-y, so it is BUILTIN (no -DMODULE).
  `lx_emul/kimpl/lx_bdev.c` supplies the *shim* `struct block_device` (there is
  no VFS inode) plus the bdi/claim/bg helpers device_add_disk needs.
- Match table: virtio-pci's driver id table is the vendor wildcard 1af4:ANY that
  every virtio driver shares. `kld/families/virtio_blk.manifest` overrides it
  with `pci_ids 0x1af4:0x1042 0x1af4:0x1001`, so virtio_net (1af4:1041) and
  virtio_blk (1af4:1042) can both be in one table without claiming each other.
- **Not done:** this is a disk inside the container. Kurono cannot open, mount
  or see it as `/dev/vda` yet. That needs the broker's disk class
  (`KLD_OP_DISK_*`) plus a Kurono BlockDev backend - the next step, and the same
  one usb-storage waits on.

### virtio-gpu  (QEMU modern-only + IOMMU, PCI 1af4:1050) - PASS, KMS + 2D render

- Boot: `kurono.kldtest=virtio_gpu`, **`-device
  virtio-gpu-pci,disable-legacy=on,iommu_platform=on`** (the same modern and IOMMU
  rule as virtio-net and blk: without `iommu_platform=on` the ring takes virtio's
  non-DMA path, QEMU sees zero-sized descriptors and no command reaches the emulated
  GPU). Runner: `kld/tests/regress_drm_virtio_gpu.sh`.
- Result: the unmodified upstream `drivers/gpu/drm/virtio` driver probes, a drm
  device registers on minor 0, the kdrm client sets 1280x800 on connector
  `Virtual-1`, and the host screendump of the device matches **1024000/1024000
  pixels exactly**. The whole chain (resource create, backing attach,
  TRANSFER_TO_HOST, SET_SCANOUT, RESOURCE_FLUSH) ran against the emulated GPU.
  `[kldtest] virtio_gpu PASS connectors=1 modes=26`, 0 stubs/warns.
- Render side (`kld/tests/dri_app.c` test 19, `kurono.kld.dri.test=19`): the
  2D device has `3D_FEATURES=0`, so EXECBUFFER returns -ENOSYS and CONTEXT_INIT
  returns -EINVAL. RESOURCE_CREATE (PIPE_2D only), RESOURCE_INFO, MAP+mmap,
  TRANSFER_TO_HOST and WAIT nowait run, and the same flow works on
  `/dev/dri/renderD128` (every one of those ioctls is DRM_RENDER_ALLOW). The
  transfer's fence is seen signaled after about 10 ms when polled with NOWAIT.
- **3D/virgl works with `tools/gpu/run.sh`**, tested with glmark2 on virgl. Started
  plainly, without that script, it does not work: `-device virtio-gpu-gl-pci -display
  egl-headless` exits at startup with exactly:
  `qemu-system-x86_64: egl: no drm render node available` /
  `qemu-system-x86_64: egl: render node init failed` (there is no
  `/dev/dri/renderD128` on the WSL2 host). Without an EGL render node QEMU offers no
  virgl feature, and a plain virtio-gpu boot traces `virtio_gpu_features virgl 0`
  and only 2D commands. Testing the 3D submit ioctls needs a host with a DRM render node.
- The dma-buf test (`kld/tests/regress_wl_dmabuf.sh`): the Wayland server accepts a
  `zwp_linux_dmabuf_v1` buffer from this DRM client (create_params, add over
  SCM_RIGHTS, create_immed) and blits its dma-buf frames. The desktop screendump
  contains the client's pattern, found at 352,259 on a 1024x768 desktop. Test 20
  allocates the dma-buf the way each family gives one: a virtio 2D resource here
  (the same RESOURCE_CREATE/MAP path as test 19), a dumb buffer on cirrus and bochs.
  The rig takes `DRI_FAMILY=drmcirrus|bochs` (default virtio_gpu). On the VGA-class
  families it adds `kurono.kld.display=mirror`, so the desktop can be read from that
  card's screendump, since two VGA adapters make the native stdvga scanout unreadable.
  virtio_gpu and drmcirrus PASS through the identical server code. bochs stops at the
  mmap of its TTM vram dumb buffer, the known container limitation (`notes/oc_dri_STATE.md`:
  vmf_insert_pfn_prot refuses, needs the page-alias op).

### usbxhci  (QEMU `-device qemu-xhci` + `-device usb-kbd`, PCI 1b36:000d) - PASS

- Boot: `kurono.kldtest=usbxhci kurono.sched=2`,
  `-device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0`. Runner:
  `notes/kld/runusb.sh TAG 200`.
- Result: the unmodified xhci driver probes the controller, both root-hub
  descriptors are read, the hub driver finds 4 ports on each, addresses the
  port-1 keyboard over control transfers, usbhid reads its report descriptor,
  hid-core builds the HID device, hid-generic starts it and the input core
  registers it:
  ```
  input: QEMU QEMU USB Keyboard as /input0
  input,hidraw0: USB HID v1.11 Keyboard [QEMU QEMU USB Keyboard] on usb-0000:00:05.0-1/input0
  [kldtest] usbxhci PASS (roots=2 devices=1 total=3 vid=0x0627 pid=0x0001
            class=0 speed=3 hid=1 hdev=0x06270001 hbus=0x3 hdrv=hid-generic)
  ```
  Census: 540 needed / 427 real / 39 stubbed / 0 missing = **92%**. The stubs
  are cold (AMD/Intel port quirks, `usb_asmedia_*`, suspend-report, d_path,
  scsi `sg_pcopy_*`, gen_pool) - none on the probe/enumerate/input path.
- Container: usbcore (usb/hub/hcd/urb/message/driver/config/generic/quirks/
  port/hcd-pci + usb-common) + the xhci hcd + usbhid (hid-core/hiddev/
  hid-pidff) + the shared hid core (hid-core/hid-input/hid-generic/hidraw) and
  the input core. Module entries the family init runs, in order: `usb_init`,
  `hid_init` (usbhid registers its usb_driver), `hid-generic` register, then
  `xhci_pci_init` (whose probe only schedules the hub workqueue).
- **The decisive shim fix: `lx_bus`'s bind must fall back to `drv->probe` when
  the bus has no `probe`.** `really_probe()` does exactly that; `usb_bus_type`
  has no `.probe`, so before this the generic usb device driver never ran, no
  configuration/interfaces appeared, the root hub stayed unconfigured and no
  device was ever enumerated - though both root hubs were "registered".
- Other shims: `pci_get_subsys`/`pci_get_device` (only the granted device can
  match), `pci_choose_state` (D0 - no suspend), `iommu_get_domain_for_dev`
  (NULL), `add_device_randomness`, `no_seek_end_llseek`, `__register_chrdev`,
  `pm_runtime_barrier`+`dev_pm_qos_*` (the usbcore port model),
  `usb_acpi_power_manageable`/`_set_power_state`/`_port_lpm_incapable` (no ACPI
  namespace -> the CONFIG_ACPI=n answers), `param_ops_string`, `strlcat` (moved
  to shared lx_misc.c). xhci is class-matched, so `kld_broker`'s PCI find now
  accepts `PCI_ANY_ID` for a PINNED container only.
- Kernel gating: the container embeds only on an explicit take of an xhci
  controller (`KldAuto::UsbKldOwned` -> `USB::Init` stands down);
  `kurono.kldtest=<non-nic>` no longer waits for an eth0 that a usb/display
  family never attaches.

### usb-storage  (QEMU `-device usb-storage` behind `-device qemu-xhci`, PCI 1b36:000d) - PASS (container), not a host /dev yet

- Boot: `kurono.kldtest=usb_storage kurono.sched=2`, **`-device
  qemu-xhci,id=xhci` + `-device usb-storage,drive=usbstick,bus=xhci.0`** backed
  by a 4 MiB image. Runner: `bash notes/kld/runusbs.sh TAG 150`.
- Result:
  ```
  [kldtest] usb_storage PASS (roots=2 devices=1 total=3 vid=0x46f4 pid=0x1
            class=0x0 speed=5 disk=sda capacity_sectors=8192)
  ```
  The emulated stick enumerated end to end in the container: xhci probe ->
  hub_wq reads the QEMU USB HARDDRIVE descriptor -> usb-storage probe (BOT
  transport) -> the SCSI scan issues INQUIRY ("Direct-Access QEMU HARDDISK") ->
  sd binds the LUN (read capacity, `sda`, 8192 sectors) -> `device_add_disk`
  publishes the shim `block_device`. This is the second driver on the
  session-11 block core (virtio-blk was the first), and the same disk the
  `virtio_blk` section says is not a Kurono `/dev` yet.
- Container: the usbxhci source set (usbcore + the xhci hcd, no HID) **plus**
  the USB mass-storage transport (drivers/usb/storage), the SCSI mid layer +
  sd_mod (`SCSICORE_SRCS`) and the real block core (`BLOCKCORE_SRCS`). Module
  entries the family init runs, in order: `usb_init` (usb bus + hub driver),
  usb-storage's `module_init`, sd's `module_init`, then `xhci_pci_init` whose
  probe schedules the hub workqueue. `init_scsi` is obj-y and already ran
  through `lx_corelib_init`.
- The hard-won shim fixes (each was a real rc=42 abort in the boot log):
  - **`usb_init()` must be run by the harness.** `drivers/usb/core/usb.c` is a
    MODULE here (not in `BUILTIN_usb_storage`), unlike `init_scsi`. Without it
    the usb bus + hub driver never registered and only the two root hubs
    appeared (devices=0). (The usbxhci harness already did this.)
  - **transport-class layer** (`drivers/base/attribute_container.c` +
    `transport_class.c`, both obj-y): scsi_scan/scsi_sysfs call
    `transport_setup/add/configure_device` unconditionally. A usb-storage host
    registers no transport class, so it is a walk over an empty list - imported
    (real) rather than stubbed (the stub aborted the first scan).
  - **`blk_rq_map_kern`** (`block/blk-map.c`): every `scsi_execute_cmd`
    (INQUIRY, capacity, sense) maps its buffer through it.
  - **`blk_pm_runtime_init`** (`block/blk-pm.c`): block runtime-PM init.
  - **`vscnprintf`**: no `lib/vsprintf.c` is linked; lx_corehelpers' sysfs
    formatter becomes the real symbol (SCSI command logging calls it by name).
  - **`proc_create_data`**: scsi_proc.c's `/proc/scsi/<host>/<id>` entry.
  - **`CONFIG_BLK_DEV_BSG` undef** (`lx_undef_block.h`): /dev/bsg needs a
    mounted node and a user; build the shape upstream builds with it off
    (scsi_sysfs drops the guarded bsg registration, scsi_bsg.o isn't linked).
    Build-time ABI choice, like the blk-cgroup undefs.
- Shared shim moves (every family): sysctl registration + `platform_bus` /
  `device_match_any` / `sysctl_vals` / `proc_dointvec_minmax` moved to
  `lx_misc.c` (scsi is not drm-only); `lx_broker_set_host_mode()` keeps
  `--kld-ids` from issuing a counted syscall to an absent broker.
- Census: 715 needed / 479 real / 92 stubbed / 0 missing.
- **Not done:** same as virtio-blk - the disk is inside the container. The next
  step is the broker's disk class (`KLD_OP_DISK_*`) + a Kurono BlockDev
  backend, shared by both block families.

### usbnet  (QEMU `-device usb-net` behind `-device qemu-xhci`, PCI 1b36:000d) - PASS

- Boot: `kurono.kldtest=usbnet kurono.sched=2 kurono.kldbench.port=8099`,
  **`-device qemu-xhci -device usb-net,netdev=n0`**. The kldqemu.sh form:
  `notes/kld/kldqemu.sh TAG 150 "kurono.kldtest=usbnet kurono.sched=2
  kurono.kldbench.port=8099" "-device qemu-xhci -device usb-net,netdev=n0" 8099`.
- Result: `[kldtest] usbnet PASS (attached=1 up=1 tx=12 rx=10)` at ~4.5 s guest
  time. The emulated device enumerated over the container's own xhci, usbnet
  published `usb0`, the family attached it to Kurono's eth0, DHCP bound
  10.0.2.15 and the HTTP body arrived through it.
- QEMU 10's `usb-net` presents CDC Ethernet, so the driver that actually binds
  is **cdc_ether** (the log reads `usb0: register 'cdc_ether' ... CDC Ethernet
  Device`), not rndis_host; `rndis_host` is registered next to it as upstream's
  two modules do and is there for the RNDIS firmware variants of the model.
- Container: usbcore (the usbxhci source set, no HID/input) + the xhci hcd +
  usbnet + cdc_ether + rndis_host. Module entries the family init runs, in
  order: `usb_init`, cdc_ether's and rndis_host's `module_init`, then
  `xhci_pci_init` whose probe schedules the hub workqueue. `kld_family_after_probe`
  polls `lx_net_count()` (the hub work is asynchronous; lx_main's own bringup
  can run before the net_device exists) and then runs `lx_net_bringup_all()`.
- Things this family forced out:
  - **The KLD net bridge must be wanted for a USB NIC.** `KldNet::Wanted()` was
    only set when the taken device was class-wired (02); the usb-net container
    is taken on the xhci controller (class 0c03), so `E1000::Init()` scanned
    for a native NIC, found none and left `g_use_kld` false: the container
    attached and DHCP never ran (`attached=1 up=1 tx=0 rx=0`). `evaluate_devices`
    now treats a taken `usbnet` family as a wired NIC for stand-down purposes.
  - **Two upstream modules, one link.** `MODULE_DEVICE_TABLE(usb, products)` is
    `__mod_usb__products_device_table` in both cdc_ether.o and rndis_host.o
    (the name has no module component), so the family's compile renames that
    symbol per object and gives each object its own upstream module name in
    `KBUILD_MODNAME`.
  - `dev_get_tstats64` (net/core/dev.c) was rndis_host's only data-symbol
    reference; it now lives in `lx_net.c` next to `dev_fetch_sw_netstats` and
    `netdev_stats_to_stats64`, using the tstats alloc_netdev_mqs already makes.
- Census: the family's container links 35 generated stubs, none on
  probe/open/rx/tx (the cold list is the same usb/xhci breadth the usbxhci
  section names).
- Not done: the USB net device is not exposed as a removable host NIC; it is
  the eth0 backend, exactly like the PCI nic families.

### usbnet extensions - r8152, ax88179_178a, cdc_ncm

The same container now also carries the Realtek r8152, ASIX ax88179_178a and
CDC NCM drivers (cdc_ether stays the QEMU `-device usb-net` hardware proof).
The three new devices have no QEMU model, so `tools/usbnet/emu.c` is a host-side
usb-redir device model: `cc tools/usbnet/emu.c -o usbnet_emu -lusbredirparser`,
then `USBEMU_VERBOSE=1 ./usbnet_emu PORT r8152|ax88179|cdc_ncm` and QEMU with
`-chardev socket,id=unet0,host=127.0.0.1,port=PORT -device usb-redir,chardev=unet0,bus=xh.0`.
Boot with `kurono.kldtest=usbnet kurono.sched=2 kurono.kld.usbmodel=<mode>`;
the container then probes, reads the MAC, brings the link up, sends a test
frame and sees it looped into its RX urb (`[usbnet-model] PASS ...`).
Host result lines: `PASS model=r8152 mac=1 link=1 tap=1 rc=0`,
`PASS model=ax88179 ...`, `PASS model=cdc_ncm ...`.
The r8152 model is RTL8152B (RTL_VER_01, so it needs no firmware file);
r8152's seven rtl8153/rtl8156 patch files are pinned in `lg_fw_table.h` for
real hardware. ax88179 and cdc_ncm have no firmware. cdc_ether still runs on
the real QEMU `usb-net` device: `kurono.kldtest=usbnet kurono.sched=2
kurono.kldbench.port=18099` with `-netdev user,id=n1 -device usb-net,netdev=n1,bus=xh.0`
and a host HTTP server on that port gives `PASS (attached=1 up=1 tx=.. rx=..)`.
The xHCI host-family boot test now defers native USB before the pack file is
open (`KldAuto::TestUsbOwned`), so the container gets the controller even when
the usbnet ELF is only on the KURONO partition.

### ahci  (QEMU `-device ich9-ahci`, PCI 8086:2922) - PASS

The first storage family with a real device: the unmodified Linux SATA core
(libata + libahci + the ahci pci driver) on the SCSI mid layer, sd_mod and the
real block core.

- Boot: `kurono.kldtest=ahci kurono.sched=2` with
  `-device ich9-ahci,id=ahci -device ide-hd,drive=ah0,bus=ahci.0` behind a
  4 MiB raw disk (the rig is `notes/kld/runahci.sh`).
- Result: `[kldtest] ahci PASS (sector0=4b4c44424c4b3031 bytes=512 match)` at
  ~4 s guest time, and the kernel side proves the rest over the kld0 bridge:
  `klddisk PASS`, `kldfs SHELL PASS (mount -t ext4 kld0 2048 / els / ecat)`,
  `kldfs PASS (ext4 @LBA2048, /hello.txt match)`, `kldfswr PASS
  (/kldwrite.txt write+readback)`. The container probes the controller,
  libata's async port probe links ata1 up at 1.5 Gbps, IDENTIFY classifies an
  ATA-7 QEMU HARDDISK, the SCSI scan binds sd, and the test reads sector 0
  through the family's own block core
  (bio -> blk_mq -> libata -> AHCI DMA -> IRQ -> bio_endio). It then hands the
  disk to the kernel's kld0 bridge (`lx_disk_attach_from_last`), so the kernel
  self-tests read the same sector back, then mount, list, read and WRITE a real
  ext4 on it - and the host `e2fsck -fn` of the image the guest wrote is clean,
  with `/kldwrite.txt` holding the kernel's payload. That is the whole stack:
  an upstream Linux SATA driver serving Kurono's own VFS.
- Container: `drivers/ata/{libata-core,libata-scsi,libata-eh,
  libata-transport,libata-trace,libata-sata,libata-sff,libata-pmp,libahci,
  ahci}.c` plus the SCSICORE/BLOCKCORE sets the usb_storage family already
  links. libata's `ata_init()` is a subsys_initcall, so it is in `BUILTIN_ahci`
  (via lx_corelib_init); sd and the ahci pci driver are the "modules" the
  harness runs in kernel order. TIMER/WQ upcore cores are in (libata uses
  both, and the async probe queue), and `lib/glob.c` is linked because
  `ata_dev_blacklisted()` matches the model string with the real matcher.
- Things this family forced out (both in `lx_emul`, so every family gets them):
  - **`pdev->error_state` must be normal.** `lx_pci_bind()` never set it and
    the struct is static/zeroed, but `pci_channel_io_normal` is 1. So
    `pci_channel_offline()` was true for every emulated device, and
    `ata_adapter_is_online()` - which `ata_scsi_port_error_handler()` checks
    before calling `->error_handler` - answered false. The EH silently skipped
    the port probe: no IDENTIFY, `cls=0`, no disk. Now set in `lx_pci_bind()`,
    exactly where upstream `pci_setup_device()` does.
  - **Device links are real.** `device_link_add()` was a NULL stub and
    `device_initialize()` did not init `dev->links`. libata's
    `ata_scsi_slave_alloc()` builds a link from the scsi device to the ata
    port and fails the device with -ENODEV when it is NULL. `lx_device.c` now
    has the driver-core subset: real edges, real references on both ends, the
    same flags validation, `device_link_del/remove`. No devlink class device,
    dpm_list reorder or runtime-PM link accounting - those subsystems are
    absent in the container as elsewhere.
  - CONFIG_ATA_ACPI is undefined for this family (`lx_undef_ata.h`): a
    container has no ACPI namespace and the broker grants ACPI only to the
    acpi container. The family builds the same shape CONFIG_ATA_ACPI=n does,
    consistently for every object.
- Kernel side: class 01 is normally native. `kurono.kldtest=ahci` takes
  8086:2922; `evaluate_devices()` records the take, `KldAuto::StorageKldOwned()`
  makes the native `Ahci::Init()` stand down without resetting the controller,
  and the family uses the disk runner. Nothing changes without the flag.
- Not done: the family is off by default, like every other; the image is one
  SATA disk with no partition table (kldfs resolves the whole device + LBA).

## Wi-Fi breadth (mt7925, ath11k, ath12k) - build + load + census


QEMU has no ath11k, ath12k or mt7925 model, so these families use the same fallback
as r8169 and Bluetooth: a linked container, loaded on the host, with a census. All
three are link-only families next to iwlwifi, mt7921e and rtw89, in the shared
`kld.config`. CONFIG_ATH11K, CONFIG_ATH12K and CONFIG_MT7925E stay off in the pinned
config. The explicit source lists build the same shape the census ran on, as
mt7921e already does.

| family | upstream modules in one container | host load | ids |
|---|---|---|---|
| mt7925 | mt7925e on the shared mt76+mt792x stack | driver `mt7925` registered | 2 |
| ath12k | ath12k (single module) | driver `ath12k_pci` registered | 2 |
| ath11k | ath11k core + ath11k_pci (mhi.c/pci.c) | driver `ath11k_pci` registered | 3 |

Each runs cfg80211 (`kld_init_core`) then mac80211 (`kld_init_main`) then the
pci driver's module_init, and ends with `[kld] init_module returned 0`.

- **mt7925 is exactly as complete as mt7921e**: same source list shape (mt76
  core + mt792x + its own common/pci set), the same 42 stubs and the same 0
  missing; only the family census objects differ by one core symbol
  (588 needed / 417 real / 129 core / 42 stubbed vs mt7921e's 589/417/130/42).
- **ath12k**: 598 needed / 415 real / 122 core / 61 stubbed / 0 missing.
  **ath11k**: 598 / 419 / 120 / 59 / 0. Stubs are cold (firmware, MHI, QMI
  transport); nothing in module init.
- **Two new providers** (the only non-Makefile shim change):
  - `panic_notifier_list` in the shared `lx_misc.c`. ath12k's
    `ath12k_core_register` registers a panic notifier, so the address is DATA
    and gen_stubs refuses a function stub. The chain is a real empty
    `atomic_notifier_head`; the kernel never panics from a container, so it is
    only ever a place to register.
  - `drivers/soc/qcom/qmi_encdec.c` imported into CORELIB_ath11k/ath12k:
    `qmi.c` references `qmi_response_type_v01_ei` as DATA (same refusal), and
    the file also provides the real QMI encoders/decoders the driver calls.
    Self-contained upstream source (846 lines, no device).


## Still to do

- virtio-blk: **Done on QEMU**, container and host. The driver probes, reads a
  sector, and its disk appears in the kernel as `kld0` through the broker's disk
  class (`KLD_OP_DISK_*` + `src/kernel/kld_disk.cpp`). Kurono's own
  `mount -t ext4 kld0 2048`, `els` and `ecat` reach it (see the virtio-blk section).
- usb-storage behind QEMU xhci (`-device usb-storage`): **Done on QEMU**. The disk
  enumerates as `sda` (8192 sectors) through xhci, usb-storage, the SCSI scan, sd and
  device_add_disk, and it is `kld0` too (the same disk class, see its section above).
- Intel HD Audio (`-device intel-hda -device hda-duplex`): **Done on QEMU**.
  `snd-hda-intel` plays a tone into an `-audiodev wav` file, and with
  `kurono.kld.audio=1` its ALSA PCM becomes Kurono's `AudioServer` backend. SOF is so
  far only a build, a census and a recipe. What is left needs the owner's laptop:
  `kld/SNDHDA-LAPTOP.md` (legacy HDA path) and `kld/SOF-LAPTOP.md` (DSP path), plus the
  I2C/SoundWire companion-amp family those laptops need for the internal speakers.

## r8169 (Realtek Ethernet, in most PCs) - build + load + census, no QEMU device

QEMU has no r8169, so this family is checked the fallback way: it builds clean, loads
(init_module returns 0 and it matches its real id table), gets a census, and gets a
register-level review and a laptop test plan. The container is musl-static, so it also
runs on the Linux host for the load half.

- Build: `make driver=r8169` links clean (no new warnings against the family base).
- Host load: running `./build/r8169/kld-r8169.elf` prints `init_module returned 0`,
  `[lx_pci] id_table entries = 20` (10ec:8168/8169/8125/8136/8161/8162/8167,
  1186:4300/4302, ...), `unregistered driver 'r8169'` and `container done`.
  `--kld-ids` prints the same 20 entries. On Linux the broker is absent, so no device
  binds and the run reports "kernel broker not reachable", the same message e1000e gives.
- Census: 310 needed, 254 real, 9 stubbed, 0 missing, which is **97%**. CENSUS.md still
  shows 79%, from before the ethernet-core linking this family shares with igb and e1000e.
- The 9 stubs are all cold paths: `ethnl_cable_test_alloc/free/finished`,
  `device_bind_driver`, `device_link_del`, `fwnode_find_reference`,
  `irq_wake_thread`, `linkwatch_fire_event`, `pm_system_wakeup`. None is in the open,
  xmit or rx path.
- Register-level review: r8169 is an MMIO NIC (BAR2, 0x1000 registers). It uses the
  same dma_map_single and page TX/RX descriptors as the other Realtek and Intel
  families the shim already runs, so no new DMA shape is expected. It does use
  `pci_alloc_irq_vectors` (MSI/MSI-X) like e1000e, and the broker's MSI-X path has
  already been tested.

Laptop test plan (real NIC, no QEMU model): boot
`kurono.kld.take=<r8169 bdf> kurono.kld.net=1` on a machine whose wired NIC is an
8168, 8169 or 8125. Read the serial for `[lx_pci] MATCH ... 10ec:8168`,
`[lx_net] opening eth%d`, `ndo_open returned 0`, `carrier on`, then a DHCP lease and
one `curl`. If the link never comes up, capture `[lx_net] rx frames ... tx frames ...`
(the same one-line heartbeat the other NICs print) and the register reads at open.
The 8168 PHY bring-up is the usual suspect and is the next thing to instrument.

## Bluetooth (btusb + Intel/Broadcom/Realtek/MediaTek) - build + load + census

QEMU has no Bluetooth controller, so this is the fallback shape like r8169:
build a real container, load it on the host (`init_module` returns 0), census,
and a laptop test plan (the BE200's Intel Bluetooth).

- **What was broken was the pinned config, not the shim.** The shared `kld.config`
  leaves `CONFIG_BT` off. With BT off, the bluetooth headers answer every cross-driver
  call with an inline stub guarded by IS_ENABLED(CONFIG_BT_*), or, for
  `btintel_recv_event`, with no declaration at all. So `btusb`, `btintel`, `btbcm`,
  `btrtl`, `btmtk` and `btqca` all showed FAIL(compile) in CENSUS.md ("redefinition of
  ...", "undeclared"). That is a config gap, not a compat gap.
- **Fix: one config overlay for the group**, `kld/config/bluetooth.config`, applied by
  the Makefile to any of those six driver names (a `KGEN_GROUP_OF` group next to the
  existing per-family i915 overlay). They share one `build/kgen-bluetooth` snapshot,
  and no other family sees BT on. It turns on `CONFIG_BT=m`, BR/EDR and LE, the USB
  transport (`BT_HCIBTUSB` with its BCM, RTL and MTK options) and the four protocol
  libs. `btqca` stays FAIL(compile): `CONFIG_BT_QCA` is promptless and is only selected
  by the UART transport (`BT_HCIUART_QCA`, which needs TTY and serdev). The USB transport
  never reaches it, so there is no clean way to select it here.
- **Family**: `btusb` is the usbcore set that the usbxhci family already runs
  (drivers/usb/core, no HID, no xhci) plus `btusb.c` + `btintel/btbcm/btrtl/btmtk`.
  It is multi-module: the harness runs `usb_init()` and then btusb's `module_init`.
  It is a `usb_driver`, so `kld/families/btusb.manifest` declares `usb_driver 1`, and
  `gen_match_table.sh` accepts its 0 pci ids (it adds a family entry with no match rows,
  since the kernel never auto-matches a usb driver).
- **Census** (with the overlay; without it all six failed to compile):

  | driver | needed | real | stubbed | missing | coverage |
  |---|---|---|---|---|---|
  | btusb | 229 | 155 | 74 | 0 | 68% |
  | btintel | 164 | 127 | 37 | 0 | 77% |
  | btbcm | 139 | 120 | 19 | 0 | 86% |
  | btrtl | 145 | 121 | 24 | 0 | 83% |
  | btmtk | 172 | 130 | 42 | 0 | 76% |

  The stubs are cold (firmware download/secure-send, mgmt/socket, devcoredump).
- **Host load**: `./build/btusb/kld-btusb.elf` ->
  `usbcore: registered new interface driver usbfs/hub`, `registered new device
  driver usb`, `usbcore: registered new interface driver btusb`,
  `init_module returned 0`, `container done`. That is btusb's usb_driver bound
  onto the real usbcore this track already proved.
- **New shim provider**: `bit_wait_timeout` (kernel/sched/wait_bit.c) in the
  shared `lx_sync.c` - btintel's `btintel_wait_on_flag_timeout()` installs it as
  a wait function, so gen_stubs refused a stub for the address-taken symbol.
  The body is upstream's over the family's `schedule_timeout`.

Laptop test plan (real Intel BT): boot
`kurono.kld=btusb kurono.kld.take=<BT usb id, e.g. 8087:0033>` with the container
packed. Read the serial for `usbcore: registered new interface driver btusb`, then
btusb's probe of the controller (`hci0` via `hci_register_dev`), and `btmgmt` or `kos`
reading the adapter. The firmware download path (`btintel_download_firmware`) is the
first thing that will need real bytes from `/lib/firmware`. The cold stubs above belong
to that path.


### virtio-blk / usb-storage: the host bridge is in (`kld0`)

virtio-blk proves the whole container stack: the driver probes, the real
blk-mq core dispatches, and a sector read returns the device's bytes (see the
virtio-blk section above). The way back into Kurono is the broker's disk class
(`KLD_OP_DISK_ATTACH` and friends in `src/kernel/kld_broker.h`,
`src/kernel/kld_disk.cpp`): the container's probed gendisk is registered with
Kurono's BlockDev registry as `kld0`, so the kernel's own `mount -t ext4 kld0
2048`, `els` and `ecat` reach it, and `kurono.kldtest=virtio_blk|usb_storage`
proves it end to end (kldfswr PASS). usb-storage uses the same piece.

## r8169 (Realtek Ethernet, register model) - PASS on the model

QEMU has no r8169, so this family runs against an in-container register model:
`kurono.kld.model=r8169` adds the model device `10ec:8168` at fe:00.0, the
match table takes it for `kurono.kldtest=r8169`, and the container's model
answers r8169 registers (tx config xid 0x380, MAC registers, PHYAR mdio with an
RTL8211B id, interrupt mask/status, 256-entry tx/rx rings). It probes the
unmodified driver, reads the MAC address, brings the link up through the
realtek PHY driver, sends a test frame through the tx ring, loops it into the
rx ring, raises a soft interrupt, and sees the driver's napi poll deliver it
back (`[r8169m] PASS mac=1 link=1 tx=.. rx=.. tap=..`). Boot:
`kurono.kldtest=r8169 kurono.sched=2 kurono.kld.model=r8169`. The 20-entry pci
id table covers RTL8168/8169, RTL810x/8111, RTL8125A/B/D, RTL8126A and the
OEM ids; the model exercises the RTL8168B path only. r8169's optional firmware
files (23 files in rtl_nic/) are pinned in `src/system/lg_fw_table.h` for all
r8169 pci ids; the model run needs none.

## igc (Intel 2.5G Ethernet, register model) - PASS on the model

This QEMU 10.0.13 build has no igc device, so the family runs against its own
in-container register model: `kurono.kld.model=igc` adds `8086:15f3` at
fe:00.0, `kurono.kldtest=igc` takes it, and the model answers the PCIe config
(no MSI-X capability, so the driver falls back to MSI from the software
irq path), the NVM/MAC registers, MDIC PHY and XMDIO access, the queue
registers and the 256-entry tx/rx rings. It probes the unmodified igc driver,
reads the MAC, brings the link up at 1000 Mbps full duplex, sends a test
frame through the tx ring, loops it into the rx ring, raises the MSI soft
interrupt, and sees napi deliver it back
(`[igcm] PASS mac=1 link=1 tx=.. rx=.. tap=..`). Host run: `./build/igc/kld-igc.elf
model:igc`. Boot: `kurono.kldtest=igc kurono.sched=2 kurono.kld.model=igc`.
The 16-entry pci id table covers i225/i226 variants; the model exercises one
i225-v id only. No firmware is pinned for igc. The cold xdp zero-copy and ptp
callbacks stay abort stubs (ptp registration already returns -EOPNOTSUPP).

## tg3 (Broadcom Ethernet, register model) - PASS on the model

QEMU has no tg3 device, so this family runs against an in-container register
model: `kurono.kld.model=tg3` adds `14e4:167b` (BCM5755) at fe:00.0,
`kurono.kldtest=tg3` takes it, and the model answers tg3's PCI config and
registers (NVRAM access, MDIC PHY id, MAC address, status block, MSI/line
interrupt mask and status, and the 512-entry TX/RX descriptor rings). It probes
the unmodified tg3 driver, reads the MAC address, brings the link up through
tg3's own PHY setup, sends a test frame through the TX ring, loops it into the
RX ring, raises the interrupt, and sees napi deliver it back
(`[tg3m] PASS mac=1 link=1 tx=.. rx=.. tap=..`). Host run:
`./build/tg3/kld-tg3.elf model:tg3`. Boot:
`kurono.kldtest=tg3 kurono.sched=2 kurono.kld.model=tg3`. The driver's own PCI
id table is the match table. Its four optional firmware files (tigon/*.bin)
are pinned in `src/system/lg_fw_table.h` for all tg3 ids; the model run needs
none.

## atlantic (Aquantia/Marvell Ethernet, register model) - PASS on the model

QEMU has no aqtion device, so this family runs against an in-container register
model: `kurono.kld.model=atlantic` adds `1d6a:0001` (AQC107, B0 revision) at
fe:00.0, `kurono.kldtest=atlantic` takes it, and the model answers the PCI
config, firmware mailbox/efuse window, PHY registers, interrupt mask/status and
the TX/RX rings. It probes the unmodified atlantic driver, reads the MAC from
the model's efuse words, brings the link up at 1000 Mbps, sends a test frame
through the TX ring, loops it into the RX ring, raises the interrupt, and sees
napi deliver it back
(`[atlanticm] PASS mac=1 link=1 tx=.. rx=.. tap=..`). Host run:
`./build/atlantic/kld-atlantic.elf model:atlantic`. Boot:
`kurono.kldtest=atlantic kurono.sched=2 kurono.kld.model=atlantic`. The
driver's 25-entry pci id table covers the AQC100/107/108/109/111/112, their S
variants, the D100/107/108/109 ids and the AQC113/114/115/116 (atl2) parts;
the model exercises the AQC107 B0/atl path only. No firmware files are
requested by this driver. The family also needed two emul pieces: a plain
branch `asm/jump_label.h` (the container does not patch static keys at boot,
which had sent RX through the XDP clean path) and a refusing
`devm_hwmon_device_register_with_info` (no hwmon sysfs class).

## alx (Qualcomm Atheros Ethernet, register model) - PASS on the model

QEMU has no ar816x/ar817x device, so this family runs against an in-container
register model: `kurono.kld.model=alx` adds `1969:1091` (AR8161, B0) at fe:00.0,
`kurono.kldtest=alx` takes it, and the model answers the PM capability, MDIO
PHY registers, efuse/STAD MAC words, reset handshakes, TX/RX rings and
interrupt status. It probes the unmodified alx driver, reads the MAC address,
brings the link up at 1 Gbps full duplex, sends a test frame through the TX
ring, loops it into the RX ring, raises the interrupt, and sees napi deliver
it back (`[alxm] PASS mac=1 link=1 tx=.. rx=.. tap=..`). Host run:
`./build/alx/kld-alx.elf model:alx`. Boot:
`kurono.kldtest=alx kurono.sched=2 kurono.kld.model=alx`. The driver's
7-entry pci id table covers AR8161/8162/8171/8172 and the E2200/E2400/E2500
ids; the model exercises the AR8161 B0 path only. No firmware files are
requested by this driver.

