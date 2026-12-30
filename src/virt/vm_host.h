// kurono os - background vm host runs a linux guest (alpine by default, debian with the same
// machinery) from its own kernel process, so guest time advances whether or not anything in kurono is
// looking at it. the process owns the vmcs: every vmx operation happens on it (kernel processes stay
// on the bsp).
#pragma once
#include <stdint.h>

namespace VMHost {
    enum State { VMH_OFF = 0, VMH_STARTING, VMH_RUNNING, VMH_STOPPING, VMH_FAILED };
    // DISTRO_KURONO is not in the distro table (settings never lists it): a
    // multiboot2 Kurono kernel as the guest, started only by StartKurono.
    // DISTRO_BUILDER is the linux setup's throwaway guest (StartBuilder), never listed either.
    // DISTRO_OWN ("mylinux") is the user's own installed linux from its partition
    // (virt/ownlinux.h): in the table, third after alpine and debian.
    enum Distro { DISTRO_ALPINE = 0, DISTRO_DEBIAN = 1, DISTRO_OWN = 2, DISTRO_KURONO = 3, DISTRO_BUILDER = 4 };

    // one entry per linux the vm host knows. the settings page lists this
    // table and prepare() reads the file names from it, so a new distro is one
    // entry here (plus its boot path while it is not DS_READY). index = Distro.
    enum DistroStatus { DS_READY = 0, DS_COMING_SOON = 1 };
    struct DistroDesc {
        const char* id;             // settings key value ("alpine")
        const char* name;           // "Alpine Linux"
        const char* version;        // shown under the name
        const char* kernel83;       // 8.3 names in the KURONO partition root
        const char* initrd83;
        const char* image83;
        const char* image_name;     // the same image as a user sees it ("ALPINE.IMG")
        uint32_t    default_ram_mb;
        int         status;         // DistroStatus
        const char* note;           // why it is not ready, or a one line description
    };
    int DistroCount();
    const DistroDesc* GetDistro(int i);
    int DistroIndex(const char* id);               // -1 if unknown

    // persisted choices (ui.conf, written by settings > linux)
    bool Enabled();                                // linux.enabled, default on
    int  SelectedDistro();                         // linux.distro, a DS_READY entry
    // kurono.vmdistro=debian|alpine: this boot's distro instead of linux.distro (test rig)
    void SetDistroOverride(const char* id);
    // the Use button in settings > linux (and `vm use`) saves linux.distro and drops this boot's
    // kurono.vmdistro override, which only picks the first distro. if a different guest is up, it is
    // asked to shut down cleanly (guest agent poweroff, resent every 10 s, forced after 30 s, every
    // step logged), then the chosen one starts. a stopped vm is left stopped.
    bool SelectDistro(const char* id);
    bool DistroFromCmdline();                      // kurono.vmdistro= still decides SelectedDistro
    void SetAutoSwitch(bool on);                   // kurono.vm.autoswitch=0: SelectDistro only saves, next start applies (old)
    void SetStopLegacy(bool on);                   // kurono.vm.stopwait=0: with no agent up, stop forces the guest at once
    void SetDistroSticky(bool on);                 // kurono.vmdistro.sticky=1: the boot flag outranks settings for the whole boot (old)
    void SetSwitchTest(int mode);                  // kurono.vmswitchtest=1|2: start, switch, restart, stop both distros, [vmswitch] lines (2 = power off after)
    // can distro i start: 0 yes, 1 its disk image is missing, 2 the image is fragmented,
    // 4 its kernel / initramfs files are missing, 5 the setup reserved it but its
    // download did not finish (LXSETUP.CFG pending). cached for 10 s (it reads the disk).
    // DISTRO_OWN: 0 can start, 1 no installed linux found, 6 found but refused (OwnLinux says why)
    int  DistroInstalled(int i);
    uint32_t ConfiguredRamMb();                    // what the next start uses for ram_mb 0
    bool RamFromCmdline();                         // kurono.vmram=N overrides the setting
    // linux.autostart: start the vm a few seconds after the desktop is up
    void AutostartAtBoot();
    void SetForceAutostart(bool on);   // kurono.vmboot=1 test rig
    // kurono.vmtest="cmd ;; cmd": a kernel process runs each command in the guest once
    // the guest agent is up, and logs [vmtest] lines. "@sleep N" waits N seconds. test rig.
    void SetTestCmds(const char* cmds);

    // live status for the settings page
    struct Info {
        int      state;             // State
        int      distro;
        uint32_t uptime_ms;
        uint32_t ram_mb;            // ram of the running (or last) vm
        uint32_t boots, reboots;
        bool     agent;
        bool     loop_stopped;      // the reboot loop guard stopped it
        bool     start_pending;     // autostart or restart queued
        const char* error;
    };
    void GetInfo(Info* out);
    void Restart();                                // clean stop, then start again

    void Init();                                   // spawn the host process (idempotent)
    // request a boot; ram_mb 0 = default (kurono.vmram=N or 1024). false if
    // already up.
    // refused (false, LastError says why) while linux is off in settings.
    bool Start(int distro = DISTRO_ALPINE, uint32_t ram_mb = 0);
    // boot a kurono kernel as a guest to test a build without rebooting. src is a vfs path or 8.3
    // name in the KURONO root. the guest's com1 becomes its log, tagged [gs] and also copied to
    // KURONO.LOG. there is no in-guest helper, so Stop forces it off.
    bool StartKurono(const char* src, uint32_t ram_mb, const char* cmdline, int cpus = 1);
    // the linux setup's builder: a throwaway guest that builds a distro disk image from official
    // packages. kernel and initramfs buffers must stay valid until vm is off; the disk is the target
    // image, writable, never the chunked virtual disk. net on, no gpu, no helper. reports on hvc0.
    struct BuilderSpec {
        const uint8_t* kernel; uint32_t kernel_size;
        const uint8_t* initrd; uint32_t initrd_size;
        const char* image83;           // "ALPINE  IMG"
        const char* cmdline;
        uint32_t ram_mb;
    };
    bool StartBuilder(const BuilderSpec& spec);
    // the image file changed on disk (created, rebuilt): the installed check looks again
    void ForgetInstalled();
    // ktest: a guest reboot stops the vm instead of restarting it (keeps the log)
    void StopOnReboot(bool on);
    // write the guest framebuffer (Kurono guest) as a png into the vfs.
    int  SnapKurono(const char* png_path, char* msg, int msgmax);
    void Stop();                                   // stops the guest with an agent poweroff, forced off after a timeout.
    void Kill();                                   // immediate teardown
    State GetState();
    const char* StateName();
    const char* DistroName();
    const char* LastError();
    uint32_t UptimeMs();
    uint64_t SliceCount();
    uint32_t Generation();                         // bumps on every boot

    // the guest login console (hvc0). output is kept in a scrollback ring that
    // any number of readers follow with their own cursor.
    void ConsoleWrite(const char* s, int n);
    int  ConsoleTryWrite(const char* s, int n);    // what fits now, never waits
    int  ConsoleRead(uint64_t* cursor, char* buf, int max);
    uint64_t ConsoleHead();
    void ConsoleResize(int cols, int rows);

    // the guest agent line channel (hvc1)
    bool AgentReady();
    bool StopWaitsForBoot();   // a stop was asked for and the guest is not up yet to hear it
    bool AgentSend(const char* line);              // one command, newline added
    int  AgentLastLine(char* buf, int max);
    // runs a shell command in the guest with its login environment and captures the
    // output, up to max-1 bytes and at most 60 kb. blocks the caller for up to
    // timeout_ms. returns the output length, or -1 when there is no agent or the call
    // timed out.
    int  Exec(const char* cmd, char* out, int max, uint32_t timeout_ms, int* rc = nullptr);
    // wait for a starting vm's agent; false if it failed or timed out
    bool WaitAgent(uint32_t timeout_ms);

    int  Status(char* out, int max);               // human readable summary
    void SetLogMirror(bool on);                    // copy guest console lines to the serial log
    void SetDefaultRam(uint32_t mb);
    void SetFixedMode(bool on);                    // kurono.vm.fixed=1: the old fixed ram / one cpu vm
    bool Fixed();
    void SetDiskGb(int gb);                        // kurono.vmdisk=N virtual guest disk size in gb
    int  DiskGb();                                 // configured size, 0 = classic image only
    void SetSmp(int n);
    void SetPar(bool on);                          // kurono.vm.par=1: each vcpu on its own host cpu
    bool Par();
    // how many cpus a linux guest gets by default (ThreadCpus below): one for every program cpu, so never
    // the boot cpu or the desktop, io and vm service cpus (20 cpus: 16, 12: 8, 4: 2). settings > linux may
    // set a lower limit, kurono.vm.smp=N asks for N (1 = the way back to one). memory does not depend on
    // the count. AutoSmp only plans for the old kurono.vm.vcpus=reserved mode (before PlanServiceCpus)
    bool ThreadsAllowed();   // guest cpus on schedulable threads
    int  ThreadCpus();       // how many: one per program cpu, or the limit from settings / the command line
    bool StartPending();     // a start is asked for or scheduled
    void AutoSmp(int online_cpus);
    int  ParCpus();                                // vcpus that need service cpus (0/1 = none)                            // kurono.vm.smp=N vcpus for the alpine guest (0/1 = one)
    void SetDebug(bool on);                        // kurono.vmdebug=1: guest kernel log on com1, heartbeat
}

// end of file.
