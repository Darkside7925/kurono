#pragma once
//  kurono os - dual-boot / dual-run manager
//  manages running both kurono os and linux simultaneously, or booting
//  either independently. handles grub configuration.
//
//  modes:
// 1. integrated (default)
// kurono boots as primary os, linux runs as subsystem inside it
// • same kernel space, shared memory
// • linux elf binaries run through kls syscall translation
// • deepest integration: same users, same files, same desktop
// 2. dual_active
// both boot from same grub, linux gets its own partition
// kurono's kls auto-mounts the linux ext4 partition
// • shared /home via bind mount
// • user sync via userbridge
// 3. standalone_linux
// pure linux boot from sda2 - kurono not loaded
// • standard linux kernel + initrd
// • can still access kurono partition if mounted
// 4. standalone_kurono
// pure kurono boot - no linux subsystem

#include "../kernel/types.h"

enum BootMode {
    BOOT_INTEGRATED = 0,        // kurono + linux subsystem (default)
    BOOT_DUAL_ACTIVE = 1,       // both with shared partitions
    BOOT_STANDALONE_LINUX = 2,  // pure linux
    BOOT_STANDALONE_KURONO = 3  // pure kurono
};

struct SharedDataConfig {
    bool share_home;
    bool share_tmp;
    bool share_var_log;
    bool share_etc_overlay;
    bool share_documents;
    bool share_downloads;
    bool share_desktop;
    bool sync_users;
    bool sync_groups;
    bool sync_network;
};

//  dualbootmanager - controls boot modes and partition management

class DualBootManager {
public:
    static void Init();

    static const char* BootModeName(BootMode mode);
    static bool     IsLinuxActive();
    static bool     IsKuronoActive();
    static bool     IsIntegrated();

    static SharedDataConfig* GetSharedConfig();
    static void     ApplySharedConfig();

    static void     BootIntegrated();         // start kls + init
    static void     ShutdownIntegrated();

    static void     DumpStatus(char* out, int max_out);

    static void     RegisterShellCommands(void* shell);

private:
    static BootMode         current_mode;
    static SharedDataConfig shared_config;

    // shell command handlers
    static int cmd_dualboot(void* sh, int argc, const char** argv,
                             char* out, int mx);
    // helpers
    static int pa(char* out, int pos, int mx, const char* s);
};
