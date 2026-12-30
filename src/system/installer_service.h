// installer_service.h: the privileged installer service a ring-3 installer app
// talks to. it owns the disk scan, the admin gate and the job dispatch. the
// in-kernel fallback of the same app calls these functions directly.
#pragma once
#include "../kernel/types.h"
#include "installer_proto.h"
#include "gpt_repair.h"

namespace InstallerService {

// lazy init: create the unix socket. safe to call often.
void Init();

// once per gui loop pass. cheap when no install is running.
void Pump();

// kurono.installer.auto=1: the app drives itself through the screens so a
// headless qemu run can test the whole path. test only.
void SetAuto(bool on);

// the iso's "Kurono Setup" boot (kurono.installer=1): booting the installer
// media is the person's say-so, so an in-kernel Start (the full screen setup,
// peer pid 0: the setup, or the desktop's Install icon on that boot) runs without the administrator prompt. ring-3 clients and every
// other boot still go through the admin gate.
void SetSetupBoot(bool on);

// false when this kernel image has no embedded EFI loader (the normal desktop
// boot uses the base kernel; the setup entry boots the full one).
bool PayloadAvailable();

int List(KinList* out);
int Plan(int disk, uint32_t kfs_mb, KinPlan* out);
// datafs migration: make + format KURONO-DATA in free space (see installer_disk.h).
int MakeData(int disk, uint64_t want_mb, uint8_t guid_out[16], char* why, int cap);
int Start(const KinReq& req, uint32_t peer_pid, uint32_t peer_uid, KinReply* rep);
int Status(KinStatus* out);

// gpt partition table repair: Inspect is read only. RepairNow asks the admin
// gate unless this is the setup boot (the setup's worker, peer pid 0); recovery
// calls InstallerDisk::GptRepairNow directly (no desktop there).
[[noreturn]] void AdminSelfTestEntry();   // kurono.gptadmintest=1 qemu hook
int  GptInspect(int disk, GptRepair::Info* out);
bool GptRepairNow(int disk, const GptRepair::Fingerprint& fp, GptRepair::Info* out, char* why, int cap,
                  uint32_t peer_pid, uint32_t peer_uid);

// the shell command that runs a queued install job on a launcher kernel proc.
// called by the kernel shell, not by the app.
void RegisterShellCommands(void* shell);
int  RunJob(char* out, int max_out);

// end of file.
}  // namespace InstallerService

// end of file.
