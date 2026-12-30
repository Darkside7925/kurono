// linux_get: the setup's linux and driver downloads. one job runs at a time, on its own kernel process
// ("linux-get"). the drivers come from the linux-firmware tree at a pinned tag. each file is checked
// against the size and sha256 pinned in lg_fw_table.h, then written to FIRMWARE/<FAMILY>/ on the
// KURONO partition, where kld_fw.cpp reads it.
#pragma once
#include "../kernel/types.h"

namespace LinuxGet {

enum Flags : uint32_t {
    F_GUEST    = 1u << 0,   // build the linux guest
    F_FIRMWARE = 1u << 1,   // the kld firmware for this machine
    F_REBUILD  = 1u << 2,   // the guest image may hold a system already: format it anyway
};

enum Phase {
    PH_IDLE = 0, PH_NET, PH_FIRMWARE, PH_INDEX, PH_PACKAGES, PH_VERIFY,
    PH_IMAGE, PH_BUILD, PH_INSTALL, PH_DONE, PH_FAILED, PH_CANCELLED,
};

struct Status {
    int      phase;          // Phase
    int      distro;         // VMHost::DISTRO_ALPINE / DISTRO_DEBIAN, -1 none
    uint32_t flags;
    bool     running;        // the job is on its way
    bool     guest_ok;       // the guest got built and installed this job
    bool     fw_ok;          // every firmware file landed (or none was needed)
    uint64_t bytes;          // every byte this job downloaded (kernel + builder vm)
    uint64_t phase_done;     // the current phase's bytes, of phase_total (0 = unknown)
    uint64_t phase_total;
    uint32_t rate;           // bytes per second, smoothed
    int      step, steps;    // the builder's step i of n
    int      pct;            // the whole job, 0..100
    int      fw_files, fw_have;
    uint32_t elapsed_ms;
    char     label[72];      // what it is doing, lowercase, the setup's voice
    char     detail[160];    // the builder's last line, or why it failed
};

// kurono.setup.download=0: no job ever starts, the setup has no linux page
void SetEnabled(bool on);
bool Enabled();
// kurono.lg.mirror=URL (alpine), kurono.lg.debmirror=URL, kurono.lg.ram=MB: test rig
void SetOption(const char* key, const char* value);

// start a job. false (why says) when one runs, the flags are empty, a vm is up
// that is not the builder, or the feature is off.
bool Start(int distro, uint32_t flags, char* why, int cap);
void Cancel();
bool Busy();
// something is on this image already (its first 128 kb are not all zero), or it cannot be read
bool ImageHoldsFs(const char* image83);
void GetStatus(Status* out);

// the network as the setup shows it: true with "wired, 10.0.2.15" / "wi-fi
// <ssid>, 192.168.1.20", false with "no network". cheap.
bool Online(char* line, int cap);

// the firmware this machine needs (pinned table x present pci devices): files,
// bytes, and a short line ("intel wi-fi (iwlwifi): 2 files, 2.2 MB").
int  FirmwarePlan(uint64_t* bytes, char* line, int cap);

// the firmware this machine needs that the setup ISO carries:
// the same pci scan FirmwarePlan runs, filtered to what WiFiFw::Read serves.
// name[i] is the driver request name (WiFiFw::Read); family[i] is "" for the
// shared regulatory.db/.p7s; size/sha are the pin; blob is the lg_fw_blobs
// index (the store 8.3 name LGnnnnnn.BIN linux_get.cpp writes). up to max
// entries; returns the count (0 none). the installer copies these onto the new
// KURONO partition at FIRMWARE/, exactly what a later download would write.
int  CarriedPlan(const char** name, const char** family, uint32_t* size,
                 const char** sha, int* blob, int max);

// what the setup page quotes: rough download size and the image size
uint64_t EstimateBytes(int distro);
uint32_t ImageMb(int distro);

// LXSETUP.CFG in the KURONO root records the setup's choice and how far it
// got. -1 none / unreadable. state: 0 pending, 1 ready.
int  RecordedDistro(int* state);
int  ReadRecord(int* state);   // the same, always from disk
// write it (the setup, before and after its job)
void Record(int distro, int state);

// kurono.lgtest=alpine|debian|fw[+fw][+rebuild]: once the network is up, one job
// runs. then the built guest is started and its guest agent is asked for uname.
// the log gets "[lgtest] PASS" or "[lgtest] FAIL why". +fw (or fw alone) adds
// the firmware.
void BootTest(const char* spec);
bool BootTestPending();
[[noreturn]] void BootTestEntry();

}  // namespace LinuxGet

// end of file.
