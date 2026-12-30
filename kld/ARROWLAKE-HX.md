# Arrow Lake-HX iGPU: driver, IP versions and PCI ids

The laptop used for this is an Intel Core Ultra 7 255HX (Arrow Lake-HX). Its integrated GPU is
`8086:7d67` (PCI 00:02.0, class 0x0300; the hwreport on that machine, `docs/developers/hwreport.md`,
carries it). This note records, from the pinned Linux tree (`KLD_KERNEL_VERSION` = 6.12.99), which
driver binds it, what graphics, media and display IP versions it reports, and which PCI ids belong
to the family. The tree paths are given so each line can be checked against the source.

## Which driver: i915, and xe only with an explicit force

Both i915 and xe claim `7d67` in this kernel, but the default binding differs:

- **i915 claims it and binds by default.**
  - `drivers/gpu/drm/i915/i915_pci.c:873` lists
    `INTEL_MTL_IDS(INTEL_VGA_DEVICE, &mtl_info)`.
  - `include/drm/intel/i915_pciids.h:792` `INTEL_MTL_IDS` expands to
    `INTEL_ARL_IDS(...)` first, and `INTEL_ARL_S_IDS` (`:783`) is
    `0x7D67, 0xB640`.
  - `mtl_info` (`i915_pci.c:763`) does **not** set `require_force_probe`, so
    `i915_pci_probe` (`i915_pci.c:958`, the force-probe gate at `:964`) does not
    refuse it. i915 binds.
- **xe claims it but refuses unless forced.**
  - `drivers/gpu/drm/xe/xe_pci.c:390` lists `XE_ARL_IDS(..., &mtl_desc)`, and
    `include/drm/intel/xe_pciids.h:178` `XE_ARL_IDS` includes `0x7D67`.
  - `mtl_desc.require_force_probe = true` (`xe_pci.c:332`), so `xe_pci_probe`
    (`xe_pci.c:772`, gate at `:779`) returns `-ENODEV` and prints
    "use xe.force_probe='7d67' and i915.force_probe='!7d67'". xe only binds if
    both module params are set to move the device to it.

Consequence for KLD: the i915 family in `kld/families/i915.manifest` targets the
right driver for this machine. No `force_probe` is needed to make i915 accept
the device; on the register model the family already reports the same
"Found METEORLAKE ... display version 14.0" the real device would (see the model
run section below).

## PCI ids in the Arrow Lake family

From `include/drm/intel/i915_pciids.h:775-790` (`INTEL_ARL_*_IDS`):

| subplatform | ids | macro |
|---|---|---|
| ARL-H | `0x7D51`, `0x7DD1` | `INTEL_ARL_H_IDS` |
| ARL-U | `0x7D41` | `INTEL_ARL_U_IDS` |
| ARL-S | `0x7D67`, `0xB640` | `INTEL_ARL_S_IDS` |

`0x7D67` is the ARL-S (desktop/desktop-class) id; it is the one this laptop
reports. The subplatform is chosen at probe by id, not by a register:
`intel_device_info_subplatform_init` (`drivers/gpu/drm/i915/intel_device_info.c:222`)
matches the device id against `subplatform_arl_{h,u,s}_ids` and sets the
platform bit. So a future run can tell ARL-H from ARL-U from ARL-S purely by the
id; the family is INTEL_METEORLAKE with an ARL subplatform bit.

## Graphics / media / display IP versions

Arrow Lake is a GMD_ID platform: the static tables carry only sanity-check
values, and the real versions come from the GMD_ID registers.

- **Graphics and media: read from GMD_ID at runtime.** `mtl_info`
  (`i915_pci.c:763`) sets `has_gmd_id = 1` and carries placeholder
  `graphics.ip.ver = 12 / rel 70`, `media.ip.ver = 13`. xe's `graphics_ip_map`
  / `media_ip_map` (`xe_pci.c:352-365`) map the GMD_ID arch field:
  `1270/1271` is Xe_LPG, `1274` is Xe_LPG+, `2001/2004` is Xe2, and for media
  `1300` is Xe_LPM+, `1301/2000` is Xe2. ARL reports Xe_LPG graphics and Xe_LPM+
  media (the same IP as Meteor Lake in this generation).
- **Display: GMD_ID_DISPLAY, decoded directly.** The register is
  `_MMIO(0x510a0)` (`drivers/gpu/drm/i915/i915_reg.h:2886`), with the arch in
  bits 31:22, release in 21:14, step in 5:0
  (`probe_gmdid_display`, `drivers/gpu/drm/i915/display/intel_display_device.c:1337`).
  The `gmdid_display_map` (`:1328`) holds `{14,0}` for `xe_lpdp_display`, `{14,1}` for
  `xe2_hpd_display` and `{20,0}` for `xe2_lpd_display`.
  The native read-only probe of this laptop's iGPU captured the raw value
  `0x0380000c`. Decoded, that is **arch 14, release 0, step 12**, so the display IP is
  **14.0** (`xe_lpdp_display`, `XE_LPDP_FEATURES` in `intel_display_device.c:1175`).
  This matches the model run line "Found METEORLAKE (device ID 7d67) display version 14.0
  stepping A0".

So: Graphics IP = Xe_LPG (GMD_ID, ~12.70 on the static fallback), Media IP =
Xe_LPM+ (13), Display IP = 14.0 (Xe_LPD+). Arrow Lake in 6.12.99 is a
Meteor-Lake-generation IP with an ARL subplatform id.

## Firmware the display path wants (pinned linux-firmware)

From `drivers/gpu/drm/i915/display/intel_dmc.c` and
`drivers/gpu/drm/i915/gt/uc/intel_uc_fw.c`, and the uC/GSC compatibility checks:

| blob | path | needed for |
|---|---|---|
| DMC | `i915/mtl_dmc.bin` | display power / DC states. Fetched from the linux-firmware tag; the DMC program RAM is written by i915 (the model counts those writes). |
| GuC | `i915/mtl_guc_70.bin` | submission. **Not needed for display-only**: without it i915 declares the GT wedged and display probe continues. |
| HuC (on GSC) | `i915/mtl_huc_gsc.bin` | media auth; not on the display path. |
| GSC | `i915/mtl_gsc_1.bin` | HDCP/PXP; not on the display path. |

The display path needs **only `i915/mtl_dmc.bin`**. The model run loaded
"i915/mtl_dmc.bin (v2.23)", so the pinned blob and the version the driver
expects agree. GuC/HuC/GSC are for render (D7) and are out of scope for the
display bring-up.

## What the register-model run proves

With `kurono.kld.model=i915:edp` and the DMC firmware embedded
(`KURONO_KLD_FW=1`), the i915 family against the model device logs:

```
[kld-model] i915 model device 8086:7d67 at fe:00.0 (no hardware)
[INFO] 0000:fe:00.0: [drm] Found METEORLAKE (device ID 7d67) display version 14.0 stepping A0
[INFO] 0000:fe:00.0: [drm] Finished loading DMC firmware i915/mtl_dmc.bin (v2.23)
[ERR ] 0000:fe:00.0: [drm] *ERROR* GT0: GuC firmware ... fetch failed
[ERR ] 0000:fe:00.0: [drm] *ERROR* GT0: Failed to initialize GPU, declaring it wedged!
[INFO] [drm] Initialized i915 1.6.0 for 0000:fe:00.0 on minor 0
[kld-i915] probe left a drm device
```

i915 identifies the device, reads display IP 14.0, loads and programs the DMC,
finds no GuC (expected in the display-only path), declares the GT wedged,
and finishes **registering a drm device** ("Initialized i915 ... on minor 0").
That is "display found" in the QEMU model: the probe runs to completion.
