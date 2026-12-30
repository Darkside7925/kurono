//  kurono os - dual-boot / dual-run manager - implementation

#include "dual_boot.h"
#include "../shell/clistyle.h"
#include "kls.h"
#include "linux_kernel.h"
#include "linux_init.h"
#include "linux_devices.h"
#include "linux_signals.h"
#include "shared_mount.h"
#include "user_bridge.h"
#include "../kernel/heap.h"
#include "../kernel/time.h"
#include "../drivers/serial.h"
#include "../shell/shell.h"
#include "../virt/hypervisor.h"

BootMode         DualBootManager::current_mode = BOOT_INTEGRATED;
SharedDataConfig DualBootManager::shared_config;

int DualBootManager::pa(char* out, int pos, int mx, const char* s) {
    while (*s && pos < mx - 1) out[pos++] = *s++;
    out[pos] = 0;
    return pos;
}

static bool db_seq(const char* a, const char* b) {
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == 0 && *b == 0;
}

//  initialization

void DualBootManager::Init() {
    current_mode = BOOT_INTEGRATED;

    // default shared data config - everything shared
    shared_config.share_home = true;
    shared_config.share_tmp = true;
    shared_config.share_var_log = true;
    shared_config.share_etc_overlay = true;
    shared_config.share_documents = true;
    shared_config.share_downloads = true;
    shared_config.share_desktop = true;
    shared_config.sync_users = true;
    shared_config.sync_groups = true;
    shared_config.sync_network = true;

    SerialLogger::Log("[DualBoot] Manager initialized - mode: ");
    SerialLogger::Log(BootModeName(current_mode));
    SerialLogger::Log("\r\n");
}

//  boot mode

const char* DualBootManager::BootModeName(BootMode mode) {
    switch (mode) {
        case BOOT_INTEGRATED:       return "Integrated (Kurono + Linux)";
        case BOOT_DUAL_ACTIVE:      return "Dual Active";
        case BOOT_STANDALONE_LINUX:  return "Standalone Linux";
        case BOOT_STANDALONE_KURONO: return "Standalone Kurono";
        default:                     return "Unknown";
    }
}

bool DualBootManager::IsLinuxActive() {
    return current_mode == BOOT_INTEGRATED ||
           current_mode == BOOT_DUAL_ACTIVE ||
           current_mode == BOOT_STANDALONE_LINUX;
}

bool DualBootManager::IsKuronoActive() {
    return current_mode == BOOT_INTEGRATED ||
           current_mode == BOOT_DUAL_ACTIVE ||
           current_mode == BOOT_STANDALONE_KURONO;
}

bool DualBootManager::IsIntegrated() {
    return current_mode == BOOT_INTEGRATED;
}

//  shared data

SharedDataConfig* DualBootManager::GetSharedConfig() { return &shared_config; }

void DualBootManager::ApplySharedConfig() {
    // mount shared directories based on config
    if (shared_config.share_home) {
        SharedMountMgr::Mount("/home", "/home", SM_BIND, SM_FS_KVFS, false);
    }
    if (shared_config.share_tmp) {
        SharedMountMgr::Mount("/tmp", "/tmp", SM_BIND, SM_FS_TMP, false);
    }
    if (shared_config.share_var_log) {
        SharedMountMgr::Mount("/var/log", "/var/log", SM_BIND, SM_FS_KVFS, false);
    }
    if (shared_config.share_etc_overlay) {
        SharedMountMgr::Mount("/etc", "/linux/etc", SM_OVERLAY, SM_FS_KVFS, false);
    }
    if (shared_config.share_documents) {
        // create ~/documents shared bind
        SharedMountMgr::Mount("/home/user/Documents", "/home/user/Documents",
                               SM_BIND, SM_FS_KVFS, false);
    }
    if (shared_config.share_downloads) {
        SharedMountMgr::Mount("/home/user/Downloads", "/home/user/Downloads",
                               SM_BIND, SM_FS_KVFS, false);
    }
    if (shared_config.share_desktop) {
        SharedMountMgr::Mount("/home/user/Desktop", "/home/user/Desktop",
                               SM_BIND, SM_FS_KVFS, false);
    }

    if (shared_config.sync_users) {
        UserBridge::SetAutoSync(true);
        UserBridge::Sync();
    }

    SerialLogger::Log("[DualBoot] Shared data configuration applied\r\n");
}

//  integrated boot

void DualBootManager::BootIntegrated() {
    SerialLogger::Log("[DualBoot] INTEGRATED BOOT\r\n");
    SerialLogger::Log("[DualBoot] Both Kurono OS and Linux running simultaneously\r\n");

    LinuxKernel::Init();
    LinuxKernel::Start();

    LinuxSignals::Init();

    KLS::Init();
    KLS::Start();

    LinuxDeviceBridge::Init();

    LinuxInit::Init();
    LinuxInit::Boot();

    ApplySharedConfig();

    if (VMM::GetType() == VIRT_INTEL_VTX) {
        SerialLogger::Log("[DualBoot] Intel VT-x detected - Alpine VM available for manual boot\r\n");
    } else {
        SerialLogger::Log("[DualBoot] Alpine VM unavailable for auto-start on this platform\r\n");
    }

    current_mode = BOOT_INTEGRATED;

    SerialLogger::Log("[DualBoot] INTEGRATED BOOT COMPLETE\r\n");
    SerialLogger::Log("[DualBoot] Kurono OS + Linux running as one system\r\n");
    SerialLogger::Log("[DualBoot] Same users | Same files | Same desktop\r\n");
}

void DualBootManager::ShutdownIntegrated() {
    SerialLogger::Log("[DualBoot] Shutting down integrated Linux...\r\n");

    // shutdown alpine vm if running
    if (Hypervisor::IsAlpineBooted()) {
        Hypervisor::DestroyVM();
        SerialLogger::Log("[DualBoot] Alpine VM destroyed\r\n");
    }

    LinuxInit::Shutdown();
    KLS::Stop();
    LinuxKernel::Stop();

    SerialLogger::Log("[DualBoot] Integrated Linux shutdown complete\r\n");
}

//  shell integration

void DualBootManager::RegisterShellCommands(void* shell) {
    Shell* sh = (Shell*)shell;
    if (!sh) return;
    sh->RegisterCommand("dualboot",    cmd_dualboot,    "Dual-boot status");
}

int DualBootManager::cmd_dualboot(void*, int argc, const char** argv,
                                    char* out, int mx) {
    if (argc < 2 || db_seq(argv[1], "status")) {
        DumpStatus(out, mx);
        return (int)strlen(out);
    }
    return pa(out, 0, mx, "Usage: dualboot [status]\n");
}

//  status dumps

void DualBootManager::DumpStatus(char* out, int max_out) {
    int p = 0, mx = max_out;
    auto shared = [&](const char* label, bool on) {
        p = Cli::RowState(out, p, mx, label, on ? Cli::GOOD : Cli::OFF, on ? "shared" : "separate");
    };
    p = Cli::Title(out, p, mx, "Dual boot", BootModeName(current_mode));
    p = Cli::RowState(out, p, mx, "kurono", IsKuronoActive() ? Cli::GOOD : Cli::OFF,
                      IsKuronoActive() ? "active" : "inactive");
    p = Cli::RowState(out, p, mx, "linux", IsLinuxActive() ? Cli::GOOD : Cli::OFF,
                      IsLinuxActive() ? "active" : "inactive");
    p = Cli::RowState(out, p, mx, "together", IsIntegrated() ? Cli::GOOD : Cli::OFF,
                      IsIntegrated() ? "yes, same users, files and desktop" : "no");
    p = Cli::Group(out, p, mx, "Shared with Linux");
    shared("/home", shared_config.share_home);
    shared("/tmp", shared_config.share_tmp);
    shared("users", shared_config.sync_users);
    shared("network", shared_config.sync_network);
    p = Cli::Put(out, p, mx, "\n");
}
