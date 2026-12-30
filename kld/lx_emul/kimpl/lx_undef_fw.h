// lx_undef_fw: the container-only view of drivers/base/firmware_loader/main.c,
// force-included for that ONE translation unit (and nothing else).
//
// There is no suspend/resume, no reboot notifier consumer and no syscore phase
// in a container: a driver's firmware request is a single open/read, so the
// whole FW_CACHE machinery (the per-device cache, the async cache fill,
// dpm_for_each_dev, the PM/reboot/syscore notifier registrations) would be dead
// code that still forces a bottom-layer provider for each hook. Undef'ing
// CONFIG_FW_CACHE removes that block instead of stubbing it, which is the same
// trick lx_undef_timer.h / lx_undef_wq.h use.
//
// The two decompressors are undef'd for the same reason: a firmware file in the
// container is served raw by the broker, never as .zst/.xz.
//
// Only firmware_loader internal structs are affected (struct fw_cache and the
// fw_state enum in drivers/base/firmware_loader/firmware.h); nothing a driver
// includes changes layout, so the rest of the family is untouched.
#undef CONFIG_FW_CACHE
#undef CONFIG_FW_LOADER_COMPRESS_ZSTD
#undef CONFIG_FW_LOADER_COMPRESS_XZ
#undef CONFIG_FW_LOADER_USER_HELPER
#undef CONFIG_FW_LOADER_USER_HELPER_FALLBACK
// end of file.
