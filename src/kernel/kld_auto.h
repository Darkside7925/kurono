// KLD auto-match: pick the driver container from the ids the driver declares.
//
// The match table is generated at build time by kld/tools/gen_match_table.sh
// from each built family's own pci id table (the container's --kld-ids mode
// prints it). Nothing here knows a device id: the kernel only implements
// Linux's matching rule (drivers/pci/pci-driver.c pci_match_one_device) over
// that table, plus the native-owner skip rule and the per-family flags from
// kld/families/<family>.manifest.
//
// kurono.kld=auto turns this on. Without the flag nothing in this file runs
// and the boot is byte-for-byte the old one.
//
//

#pragma once

#include "types.h"

namespace KldAuto {

// one pci id entry, in the order the driver declares it.
struct MatchId {
    uint32_t vendor;
    uint32_t device;
    uint32_t subvendor;
    uint32_t subdevice;
    uint32_t class_id;
    uint32_t class_mask;
};


// a family's slice of kld_auto_ids, plus its manifest properties.
struct MatchFamily {
    const char* name;
    uint32_t flags;
    uint32_t first_id;
    uint32_t id_count;
    // manifest bar_window lines, "<bar>:<lo>-<hi>,...;<bar>:..." (hex,
    // inclusive offsets), or null.
    const char* bar_window;
};

// from kld/families/<family>.manifest: the family needs to map the BAR page
// that holds the MSI-X table (its own registers share that page). the broker
// grants that page only to a device matched to this family.
constexpr uint32_t FAMILY_NEEDS_MSIX_TABLE_PAGE = 1u << 0;
// the family may use the legacy VGA port range through the broker, and only
// when its granted display device is the one decoding those ports.
constexpr uint32_t FAMILY_LEGACY_VGA = 1u << 1;
// the family drives a display adapter through the kld display bridge; required
// for DISPLAY_ATTACH, independent of whether it also needs legacy vga ports.
//
constexpr uint32_t FAMILY_DISPLAY = 1u << 2;
// from line_irq=acpi|pci and platform_mmio=acpi: the families allowed to take
// a line interrupt (or map a platform MMIO range) through the broker.
constexpr uint32_t FAMILY_LINE_IRQ_ACPI        = 1u << 3;
constexpr uint32_t FAMILY_LINE_IRQ_PCI         = 1u << 4;
constexpr uint32_t FAMILY_PLATFORM_MMIO_ACPI   = 1u << 5;
// version of the flag bit layout above. gen_match_table.sh copies this number
// into the table; the kernel refuses a table with another (or no) version, so a
// stale table can never grant the wrong privileges. bump it with any change to
// the bits.
constexpr unsigned FLAG_LAYOUT_VERSION = 3;   // 3: bits 6-8 and MatchFamily.bar_window
// d4 manifest properties: opregion 1 (the broker may map the device's
// graphics opregion read-only), bar_policy 1 (kurono.kld.bar=ro|window
// applies to this family's bars), host_bridge_read 1 (read-only config of
// 00:00.0).
constexpr uint32_t FAMILY_OPREGION = 1u << 6;
constexpr uint32_t FAMILY_BAR_POLICY = 1u << 7;
constexpr uint32_t FAMILY_HOST_BRIDGE_READ = 1u << 8;

// the generated table (kld/build/kld_match_table.cpp) is reached through four
// weak accessor functions, so a default build without it links: a null
// function pointer means "no table".

// vt-d flags (kurono.kld.iommu=0, .iommutest=1, .iommuaw=39|48). parsed for
// every kld boot, including the legacy bench path that never calls BootInit.
//
void ParseIommuFlags(const char* boot_cmdline);

// parse the flag and the take override before Network::Init, and tell the
// native NIC drivers to stand down when an embedded family can drive a NIC.
// called from the boot cmdline parser.
void BootInit(const char* boot_cmdline);
// model rig flags used by late-started families (kurono.igpu.test=healthfail,
// kurono.kld.model.wlog=1) when kld=auto is not set.
void ParseModelRigs(const char* boot_cmdline);
// kurono.kldtest=<family>: build the synthetic take for that family's QEMU
// device id and run the same BootInit. returns false for a family with no QEMU
// id mapping (the caller logs it and ignores the flag).
bool BootInitTest(const char* family);
// H2: call once the KURONO partition is readable and before Network::Init:
// re-runs the native-driver stand-down decision, because a container that
// lives only as a pack file (KLD*.ELF) cannot be seen by BootInit. no-op
// without a match table or with kurono.kld.disk=0.
void RecheckStandDown();

// no kurono.kld flag: start the container for a wi-fi card when one is there,
// everything else stays native. true = spawn RunnerEntry.
bool BootInitDefault(const char* boot_cmdline);
// a late BootCfg decision made this a safe boot: clear the pending standby and
// KLD ownership before Network::Init.
void CancelForSafeBoot();
// start one family by name with no pci pin (the touchpad). false = no image
// or already running.
bool StartFamily(const char* name);
// a driver that gave up starts again ("Try again" in settings, `kld reload`). name: what the
// start guard calls it, or the family. false = nothing to start.
bool TryAgain(const char* name);
// kurono.touchpad=0|1 for this start: the switch in settings does not count then
void SetTouchpadFlag(bool on);
// what the i2chid container is started for: the touchpad, the battery reader
// (battery, charger, lid), or both. call before StartFamily.
void SetPowerWanted(bool touchpad, bool battery);

// true when a usb host family was handed an xhci controller (an explicit take
// of one, or kurono.kldtest=usbxhci). the native xhci driver must then leave
// the controller alone; it is read in USB::Init, after BootInit set it.
//
bool UsbKldOwned();
// a named kldtest asks a usb-host family for the controller: defer native USB
// before the KURONO pack file is open.
bool TestUsbOwned();
// start a family that owns no pci device (the camera container), with one
// optional argument. false: no image for it.
bool StartPlatformFamily(const char* family, const char* arg);
// kurono.kldtest=ahci (or an explicit take of a sata controller): the native
// Ahci::Init must leave the controller alone.
bool StorageKldOwned();

// kurono.kldtest=<family>: only a nic family wants the kernel's dhcp+curl
// runner; every other family proves itself from the container's own log.
//
bool TestNeedsNetRunner(const char* family);
// kurono.kldtest=<family> also starts KldDisk::SelfTestEntry for a family that
// hands its probed gendisk to the kernel's BlockDev registry.
bool TestNeedsDiskRunner(const char* family);
// kurono.kldtest=usbxhci also starts KldInput::SelfTestEntry: the container's
// usbhid forwards a keyboard report and the kernel must see it in InputManager.
//
bool TestNeedsInputRunner(const char* family);
// kurono.kld.hid=tablet: the usbxhci boot test drives the usb-tablet (absolute
// pointer) half instead of the keyboard half, so the container injects an
// EV_ABS sample and the kernel proves the cursor moved. parsed from the REAL
// cmdline at the kldtest site (BootInitTest's synthetic one cannot carry it).
//
bool InputTablet();
void SetInputTablet(bool on);
// kurono.kld.replug=1: the disk self-test must expect its container to exit on
// its own and be relaunched, so it watches kld0 leave and come back instead of
// killing the container itself.
bool ReplugTest();
// set by the real boot-cmdline parse: BootInitTest builds a synthetic cmdline
// (only the take= token), so the flag cannot ride through BootInit.
void SetReplugTest(bool on);
// the sound families: their proof is a PCM stream, so the kernel-side runner
// has to start to read the container's result file and (bridge mode) play the
// mixer's tone.
bool TestNeedsAudioRunner(const char* family);
// families whose proof is the verdict the container writes to
// /system/tmp/<family>.result (sndhda, sof, sndusb, usbserial, virtio_gpu). The runner
// polls that file instead of fetching over eth0. This replaces TestNeedsAudioRunner
// for the result file branch.
bool TestNeedsResultRunner(const char* family);

// a kernel image (an ELF, or an EFI file with one inside) that would start without a driver
// table while this one has a table: nobody wants that swapped in or installed. an image from
// before the mark existed passes.
bool ImageLacksTable(const uint8_t* img, uint64_t len);
// the running table as the source file a build needs (kld/build/kld_match_table.cpp).
// freed by the caller with KernelHeap::Free; null without a table.
char* TableSource(uint32_t* len);

// the auto-match kernel process: scan once (through the broker's lazy scan
// data), log one decision per pci device, start one container per matched
// family that is embedded.
void RunnerEntry();
bool PlaceBars();   // kurono.kld.bars=1: give i2c controllers without an address one
void SetPlaceBars(bool on);

// Linux pci_match_one_device over the generated table. returns the first
// family whose id table matches; family_out is valid while the kernel lives.
// used by the broker's grant path and by the self check.
bool MatchDevice(uint32_t vendor, uint32_t device, uint32_t subvendor,
                 uint32_t subdevice, uint32_t class_code,
                 const char** family_out, bool* needs_table_page_out);

// same match, but only against the named family's own entries. this is the
// "family started by name" path used by the legacy flags, and the negative
// case the self check needs (a flagged family and a foreign device id).
//
bool FamilyMatchDeviceByName(const char* family, uint32_t vendor,
                             uint32_t device, uint32_t subvendor,
                             uint32_t subdevice, uint32_t class_code,
                             bool* needs_table_page_out);

// is the generated match table in this kernel? the broker uses this to log
// the reason a grant got no MSI-X table page exception.
bool TablePresent();

// flags of a family in the generated table (0 when unknown). the broker uses
// FAMILY_LEGACY_VGA on the grant path.
uint32_t FamilyFlags(const char* family);
// the family's manifest bar write window string, or null.
const char* FamilyBarWindow(const char* family);
// the family is in the generated table (its manifest properties are known).
bool FamilyKnown(const char* family);

// kurono.kld.display.legacyvga=1: allow the legacy VGA port ops even when the
// broker's sole-decoder check is not satisfied. parsed in BootInit.
bool LegacyVgaForced();

// kernel self check only: pretend the table is absent so the empty-table
// refusal and its log line are exercised.
void SetTableAbsentForTest(bool on);

// kernel self check for the MSI-X table page rule (kurono.kld.msixcheck=1).
//
void MsixPolicySelfCheck();

// synthetic device lists through the same per-device decision the boot uses:
// native ids kept, take override, unknown ids, matched but not embedded.
//
void PolicySelfCheck();

// the tiny kernel process the flag starts: sleeps, runs both self checks,
// stays parked so the scheduler has a normal live kernel task.
void MsixCheckEntry();

// the device is taken for a kld container (kurono.kld=auto + kurono.kld.take=,
// which accepts up to 4 comma separated vvvv:dddd[@bb:dd.f] specs):
// native drivers must not touch it.
void SetI2chidServe(bool on, int deaf = 0);   // kurono.kld.i2chid.serve=1, =deaf: one interrupt gets lost, =dead: none comes until the second new start
// for the check of the touchpad's start (kld_touch_check.cpp)
int  PadJob();                 // 0 no row, 1 a row nobody took, 2 taken
bool PadWanted();              // switched on, and the start guard lets it
bool PadStartAnew();
void LosePadJob();             // kurono.tp.starttest=job: the first job is lost
bool TakesDevice(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t vendor, uint16_t device);

// `kos driver list` / `kos driver restart`: every family this kernel can launch,
// its device and state, and starting/restarting one by family name.
struct FamilyStatus {
    const char* family;
    bool in_table;
    bool platform;       // no pci device (i2chid, hwsim, btusb, uvc)
    bool has_image;
    bool has_job;
    bool claimed;
    bool has_device;
    bool running;
    bool hanging;
    bool gave_up;
    bool off;
    bool stopped;
    bool never_started;
    bool no_device;
    uint32_t bdf;
    uint16_t vendor, device;
    bool native_owned;   // a native driver holds this device unless taken
    uint32_t starts;
    uint64_t since_ms;
    char reason[128];
};
int  FamilyCount();
const char* FamilyNameAt(int i);
bool FamilyStatusByName(const char* family, FamilyStatus* out);
int  StartFamilyByName(const char* family, char* why, int cap);   // 0 started, <0 refused (why says the step)
int  RestartFamily(const char* family, bool force, uint32_t wait_ms, char* why, int cap);
bool FamilyIsPlatform(const char* family);

// read-only answers for `kos hwreport`: does this kernel carry the family's
// container ELF, and which family has a container started (or queued) for this
// pci function (bus<<16 | dev<<8 | fn). null when none.
bool FamilyEmbedded(const char* family);
// start a family that owns no pci device (btusb). false when its image is not
// available. call only after RunnerEntry has spawned its own jobs.
bool StartFamily(const char* family);
const char* RunningFamilyFor(uint32_t bdf);
// one family on one device, started after the desktop is up.
// the job restarts its container twice at most.
bool ImageReady(const char* family);
bool StartLate(const char* family, uint32_t bdf);
bool LateGaveUp(const char* family);
void LateTest(int kind);                 // kurono.kld.latetest, 1 stop, 2 crash, 3 once
void StopLate(const char* family);   // kill it and do not restart it; LateGaveUp follows

// test-only btusb kill/restart handshake
void SetBtKillTest(bool on);
bool BtKillRequest();
void BtKillGo();
uint32_t BtKillLaunchSeq();
uint32_t BtKillExitSeq();
uint32_t BtKillPid();
uint64_t BtKillAs();

}  // namespace KldAuto

// end of file.
