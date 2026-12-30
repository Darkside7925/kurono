//  kurono os - background vm host (see vm_host.h)
#include "../hyper/load.h"
#include "vm_host.h"
#include "workguest.h"
#include "vm_trace.h"
extern bool g_guest_hv_bit;   // vmexit.cpp: cpuid hypervisor bit for a kurono guest
extern bool VmHostKlsGlobal();   // hypervisor.cpp: kurono.kls.vmhost=global revert flag
#include "pci_passthrough.h"
#include "hypervisor.h"
#include "vdevices.h"
#include "vlapic.h"
#include "vcon.h"
#include "vblk.h"
#include "vballoon.h"
#include "vnet.h"
#include "wlbridge.h"
#include "guest_sync.h"
#include "vaudio.h"
#include "alpine_data.h"
#include "../proc/scheduler.h"
#include "../linux/linux_syscall.h"   // kls around the host loop
#include "../proc/spinlock.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/disklog.h"
#include "../drivers/graphics.h"
#include "../kernel/types.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "guest_mem.h"
#include "../system/ui_config.h"
#include "mb2_boot.h"            // kurono guests
#define KGUEST_LOG "/home/user/vmshare/kguest.log"   // the kurono guest's com1, live
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"
#include "ownlinux.h"          // my linux
#include "../system/png_encode.h"
#include "../system/kos.h"   // kurono.safe=1: no linux autostart
#include "../hal/hal.h"          // kurono.vmswitchtest=2 powers the machine off at the end
#include "../apps/alpine_term.h"   // kurono.vmrefusetest
#include "../shell/shell.h"
#include "../system/linux_get.h"   // the setup's recorded distro

extern void (*g_hv_foreign_destroy)();

namespace {
    volatile int g_state = VMHost::VMH_OFF;
    volatile int g_req_start = 0, g_req_stop = 0, g_req_kill = 0;
    volatile int g_req_distro = VMHost::DISTRO_ALPINE;
    volatile uint32_t g_req_ram = 0;
    int      g_distro = VMHost::DISTRO_ALPINE;
    uint32_t g_ram_default = 1024;
    Process* g_proc = nullptr;
    uint64_t g_start_ms = 0, g_stop_ms = 0;
    uint64_t g_stop_sent_ms = 0;                  // the stop limit counts from here, not from the request
    uint64_t g_slices = 0, g_idle_slices = 0, g_run_us = 0;
    uint32_t g_gen = 0;
    uint32_t g_reboots = 0;
    uint64_t g_reboot_ms[4] = { 0, 0, 0, 0 };    // the last guest reboots, for loop detection
    bool     g_mirror = false;
    bool     g_debug = false;                      // kurono.vmdebug=1: kernel console on com1 too
    uint64_t g_hb_ms = 0;
    uint32_t g_mirror_budget = 0;                 // bytes mirrored per boot without vmlog=1
    const char* g_err = "";
    char     g_errbuf[200];
    // settings > linux hooks
    uint32_t g_cur_ram = 0;                       // ram of the running (or last) vm
    bool     g_ram_cmdline = false;               // kurono.vmram=N was given
    volatile bool g_loop_stopped = false;         // the reboot loop guard fired
    volatile bool g_stop_on_reboot = false;       // ktest: a guest reboot ends the run, its log stays
    volatile int  g_restart = 0;                  // start again once the stop completes
    volatile uint64_t g_start_at = 0;             // delayed start (autostart)
    // clean stop: the poweroff line is sent once the guest agent is up and resent every
    // 10 s. the guest is forced off 30 s after the request.
    const uint64_t STOP_TIMEOUT_MS = 30000, STOP_RESEND_MS = 10000;
    // a full installed system (systemd, its services) takes longer to shut down cleanly
    const uint64_t STOP_TIMEOUT_OWN_MS = 90000;
    bool     g_stop_sent = false;
    uint64_t g_stop_resend_ms = 0;
    volatile bool g_last_stop_forced = false;     // the last stop needed the forced fallback (kurono.vmswitchtest reads it)
    bool     g_autoswitch = true;                 // kurono.vm.autoswitch=0 clears it
    bool     g_distro_sticky = false;             // kurono.vmdistro.sticky=1
    bool     g_stop_legacy = false;               // kurono.vm.stopwait=0
    int      g_switchtest = 0;                    // kurono.vmswitchtest=1|2
    char     g_kg_src[128];                       // StartKurono request
    char     g_kg_cmd[1024];
    int      g_kg_cpus = 1;                       // vcpus for the next kurono guest (StartKurono)
    VMHost::BuilderSpec g_bld = {};               // StartBuilder request
    char     g_bld_img[12];
    char     g_bld_cmd[512];
    bool     g_fixed = false;                     // kurono.vm.fixed=1: eager guest ram, one vcpu
    uint64_t g_mem_log_ms = 0;
    int      g_disk_cmdline = -1;                 // kurono.vmdisk=N, -1 = not given
    bool     g_par = false;                       // kurono.vm.par=1
    bool     g_smp_explicit = false;              // kurono.vm.smp / par given on the command line
    int      g_smp = 1;                           // vcpus asked for

    const VMHost::DistroDesc g_distros[] = {
        { "alpine", "Alpine Linux", "Alpine 3.23, Linux 6.18",
          "ALPKERN BIN", "ALPINIT BIN", "ALPINE  IMG", "ALPINE.IMG", 1024, VMHost::DS_READY,
          "A small, fast Linux with apk packages" },
        { "debian", "Debian", "Debian 13, Linux 6.12",
          "DEBKERN BIN", "DEBINIT BIN", "DEBIAN  IMG", "DEBIAN.IMG", 768, VMHost::DS_READY,
          "Debian 13 trixie with its own kernel, apt and Wayland apps" },
        // the user's own installed linux: kernel, modules and root all come from its
        // partition, nothing is downloaded (virt/ownlinux.cpp)
        { "mylinux", "My Linux", "Your installed Linux",
          "", "", "MYLINUX IMG", "its own partition", 2048, VMHost::DS_READY,
          "The Linux already installed on this computer, from its own partition" },
    };
    const int g_distro_count = (int)(sizeof(g_distros) / sizeof(g_distros[0]));

    // hvc0 scrollback: one writer (the vm thread), readers follow by cursor
    const uint32_t SCROLL = 256 * 1024;
    char*    g_out = nullptr;                     // allocated when a vm first starts
    volatile uint64_t g_out_head = 0;             // total bytes ever written

    // guest agent (hvc1) line assembly
    char     g_agent_line[1024]; int g_agent_ll = 0;
    char     g_agent_last[160];

    // VMHost::Exec runs one command at a time through the guest agent.
    volatile int g_exec_busy = 0;
    volatile uint32_t g_exec_id = 0;
    volatile bool g_exec_done = false;
    volatile int g_exec_rc = -1;
    // written only by the vm thread; the caller copies it out (a timed-out
    // caller's own buffer may already be gone)
    char     g_exec_out[61440]; const int g_exec_max = (int)sizeof(g_exec_out); volatile int g_exec_len = 0;

    uint32_t parse_u(const char* s, int* adv) {
        uint32_t v = 0; int i = 0;
        while (s[i] >= '0' && s[i] <= '9') v = v * 10 + (uint32_t)(s[i++] - '0');
        if (adv) *adv = i;
        return v;
    }

    // output lines ("o<id> text") and the "done <id> <rc>" line from the guest agent.
    bool exec_line(const char* l, int n) {
        if (n >= 2 && l[0] == 'o' && l[1] >= '0' && l[1] <= '9') {
            int a = 0;
            uint32_t id = parse_u(l + 1, &a);
            if (id != g_exec_id || !id) return true;
            const char* t = l + 1 + a;
            if (*t == ' ') t++;
            while (*t && g_exec_len < g_exec_max - 2) g_exec_out[g_exec_len++] = *t++;
            if (g_exec_len < g_exec_max - 1) g_exec_out[g_exec_len++] = '\n';
            g_exec_out[g_exec_len] = 0;
            return true;
        }
        if (n >= 6 && l[0] == 'd' && l[1] == 'o' && l[2] == 'n' && l[3] == 'e' && l[4] == ' ') {
            int a = 0;
            uint32_t id = parse_u(l + 5, &a);
            if (id == g_exec_id) {
                const char* r = l + 5 + a;
                if (*r == ' ') r++;
                bool neg = (*r == '-'); if (neg) r++;
                g_exec_rc = (int)parse_u(r, nullptr) * (neg ? -1 : 1);
                g_exec_done = true;
            }
            return true;
        }
        return false;
    }
    volatile bool g_agent_ready = false;

    // console log mirror, "[g] " prefixed lines
    char     g_mline[200]; int g_mll = 0;

    void mirror(const uint8_t* b, int n, const char* tag) {
        for (int i = 0; i < n; i++) {
            char c = (char)b[i];
            if (c == '\r') continue;
            if (c == '\n' || g_mll >= (int)sizeof(g_mline) - 2) {
                g_mline[g_mll] = 0;
                if (VAudio::TraceOn()) { SerialLogger::Log("[g@"); SerialLogger::LogDec((int)Timer::GetRealMs64()); SerialLogger::Log("] "); }
                else SerialLogger::Log(tag);
                SerialLogger::Log(g_mline); SerialLogger::Log("\r\n");
                g_mll = 0;
                if (c != '\n') g_mline[g_mll++] = c;
            } else if ((unsigned char)c >= 32 || c == '\t') {
                g_mline[g_mll++] = c;
            }
        }
    }

    // guest kernel faults go to the kurono log without any debug flag, so one normal run on real
    // hardware says whether the guest stayed healthy. kernel lines only, the first five
    char g_fline[160]; int g_fll = 0; uint32_t g_faults = 0;
    bool line_has(const char* s, const char* w) {
        for (; *s; s++) { int i = 0; while (w[i] && s[i] == w[i]) i++; if (!w[i]) return true; }
        return false;
    }
    void watch_faults(const uint8_t* b, int n) {
        for (int i = 0; i < n; i++) {
            const char c = (char)b[i];
            if (c != '\n') { if (c != '\r' && g_fll < (int)sizeof(g_fline) - 1) g_fline[g_fll++] = c; continue; }
            g_fline[g_fll] = 0; g_fll = 0;
            if (!line_has(g_fline, "] BUG: ") && !line_has(g_fline, "] Oops: ") && !line_has(g_fline, "] Kernel panic") &&
                !line_has(g_fline, "] watchdog: BUG")) continue;
            if (++g_faults > 5) continue;
            SerialLogger::Log("[vmcpu] guest kernel fault: "); SerialLogger::Log(g_fline); SerialLogger::Log("\r\n");
        }
    }

    void console_sink(int idx, const uint8_t* data, int n) {
        if (idx == 0) {
            watch_faults(data, n);
            if (!g_out) return;
            uint64_t h = g_out_head;
            for (int i = 0; i < n; i++) g_out[(h + i) % SCROLL] = (char)data[i];
            __atomic_store_n(&g_out_head, h + n, __ATOMIC_RELEASE);
            Graphics::MarkUIDirty();      // an open Alpine window repaints
            if (g_mirror) mirror(data, n, "[g] ");
            else if (g_mirror_budget) {
                int k = (uint32_t)n < g_mirror_budget ? n : (int)g_mirror_budget;
                g_mirror_budget -= k;
                mirror(data, k, "[g] ");
            }
            return;
        }
        for (int i = 0; i < n; i++) {
            char c = (char)data[i];
            if (c == '\r') continue;
            if (c == '\n' || g_agent_ll >= (int)sizeof(g_agent_line) - 1) {
                g_agent_line[g_agent_ll] = 0;
                if (exec_line(g_agent_line, g_agent_ll)) { g_agent_ll = 0; continue; }
                for (int k = 0; k <= g_agent_ll && k < (int)sizeof(g_agent_last) - 1; k++) g_agent_last[k] = g_agent_line[k];
                g_agent_last[sizeof(g_agent_last) - 1] = 0;
                if (g_agent_ll >= 5 && g_agent_line[0] == 'h' && g_agent_line[1] == 'e' &&
                    g_agent_line[2] == 'l' && g_agent_line[3] == 'l' && g_agent_line[4] == 'o') {
                    if (!g_agent_ready) {
                        SerialLogger::Log("[vmhost] guest agent up: ");
                        SerialLogger::Log(g_agent_line);
                        SerialLogger::Log("\r\n");
                    }
                    if (!g_agent_ready) {
                        uint32_t cp = 0, ct = 0;
                        VBlk::ChunkStats(&cp, &ct);
                        if (ct) {
                            // the disk is bigger than the filesystem on it: grow ext4 online once the
                            // network is up (resize2fs comes with e2fsprogs-extra on Alpine, e2fsprogs on Debian)
                            const char* rz = "run sh -c 'command -v resize2fs >/dev/null || { i=0; while [ $i -lt 40 ]; do { apk add --no-cache e2fsprogs-extra || { apt-get update && apt-get install -y --no-install-recommends e2fsprogs; }; } >/dev/null 2>&1 && break; i=$((i+1)); sleep 3; done; }; resize2fs /dev/vda >/var/log/kurono-resize.log 2>&1'\n";
                            int n = 0; while (rz[n]) n++;
                            GuestConsole::Write(1, rz, n);
                        }
                    }
                    if (!g_agent_ready) {
                        // login banner for images built before the overlay shipped one: only a missing,
                        // empty or stock /etc/motd is replaced, so a user's own motd is left alone.
                        // `run` is detached, so kguest exec output is untouched and uname stays stock
                        const char* mt = "run sh -c 'f=/etc/motd; if [ ! -s $f ] || grep -q -e \"Welcome to Alpine Linux on Kurono\" -e \"programs included with the Debian\" $f; then . /etc/os-release; printf \"\\n%s, running on Kurono, a product of Amanaric.\\n\\n\" \"$PRETTY_NAME\" > $f; fi'\n";
                        int n = 0; while (mt[n]) n++;
                        GuestConsole::Write(1, mt, n);
                    }
                    if (!g_agent_ready && GuestMemoryManager::IsLazy()) {
                        // dynamic mode: the guest returns idle memory through free page reporting
                        // and free pages are not all of it: linux fills everything it ever got with cached
                        // files. a guest that has read and written next to nothing for a minute drops a quarter
                        // of its cache every 20 s and packs what is left, so whole 2 mb blocks come free
                        // (memory.reclaim needs a cgroup2 mount; without one the cache goes in one piece)
                        const char* mp = "run sh -c 'modprobe virtio_balloon; exec >/dev/null 2>&1; p=0; q=0; r=/sys/fs/cgroup/memory.reclaim; "
                            "while sleep 20; do i=$(awk \"/^pgpg/{s+=\\$2} END{print s}\" /proc/vmstat); "
                            "c=$(awk \"/^(Active|Inactive).file/{s+=\\$2} END{print int(s/1024)}\" /proc/meminfo); "
                            "if [ $((i-p)) -lt 4096 ] && [ $c -gt 128 ]; then q=$((q+1)); else q=0; fi; p=$i; "
                            "[ $q -ge 3 ] || continue; "
                            "if [ -w $r ]; then echo $((c/4))M > $r; elif [ $((q%9)) -eq 3 ]; then echo 1 > /proc/sys/vm/drop_caches; fi; "
                            "echo 1 > /proc/sys/vm/compact_memory; done'\n";
                        int n = 0; while (mp[n]) n++;
                        GuestConsole::Write(1, mp, n);
                    }
                    g_agent_ready = true;
                }
                g_agent_ll = 0;
            } else g_agent_line[g_agent_ll++] = c;
        }
    }

    // the early com1 console (earlyprintk / kurono.vmdebug)
    void pump_com1() {
        static char b[8192];
        int n;
        // a test guest's log has its own file: it stays out of this machine's log
        while ((n = Hypervisor::ReadSerialOutput(b, 256)) > 0 || (n = WorkGuest::TakeLog(b, sizeof(b))) > 0) {
            if (!WorkGuest::Wanted()) mirror((const uint8_t*)b, n, "[gs] ");
            if (g_distro == VMHost::DISTRO_KURONO && g_out) {   // a kurono guest has no hvc0: com1 is its console
                uint64_t h = g_out_head;
                for (int i = 0; i < n; i++) g_out[(h + i) % SCROLL] = b[i];
                __atomic_store_n(&g_out_head, h + n, __ATOMIC_RELEASE);
                // the whole guest log of this boot goes to a host file that can be followed live.
                // the file restarts when it passes 32 MB.
                if (KVFS::GetFileSize(KGUEST_LOG) > (32 << 20)) KVFS::WriteFile(KGUEST_LOG, "[log restarted at 32 MB]\n", 25);
                KVFS::AppendFile(KGUEST_LOG, b, (uint32_t)n);
            }
        }
    }

    uint32_t g_vm_cpu = 0xFFFFFFFF;

    void set_err(const char* a, const char* b = "") {
        int p = 0;
        while (*a && p < (int)sizeof(g_errbuf) - 1) g_errbuf[p++] = *a++;
        while (*b && p < (int)sizeof(g_errbuf) - 1) g_errbuf[p++] = *b++;
        g_errbuf[p] = 0;
        g_err = g_errbuf;
    }

    // kurono.vmrefusetest=1: each reason a start can be refused for, forced in turn at the place where
    // it is found out (refuse_test_entry)
    enum { FR_NONE = 0, FR_LINUX_OFF, FR_NO_SCHED, FR_TABLE_FULL, FR_NO_ANSWER, FR_NO_VTX, FR_AMD, FR_UNDER, FR_NO_KERNEL,
           FR_NO_IMAGE, FR_FRAGMENTED, FR_PART, FR_NO_MEMORY, FR_BAD_KERNEL, FR_COUNT };
    volatile int g_force = FR_NONE;
    bool forced(int r) { return g_force == r; }
    volatile uint64_t g_beat_ms = 0;              // the host process's last turn
    volatile uint64_t g_req_ms = 0;               // when a start was asked for

    // every start that does not happen goes through here: the window, settings and the shell show the
    // reason, the log keeps it.
    bool refuse(const char* a, const char* b = "", bool fail = true) {
        set_err(a, b);
        VmTrace::Reject(fail ? a : "another guest is busy");
        if (fail && g_state == VMHost::VMH_OFF) g_state = VMHost::VMH_FAILED;
        SerialLogger::Log("[vmhost] start refused: "); SerialLogger::Log(g_err); SerialLogger::Log("\r\n");
        Graphics::MarkUIDirty();
        return false;
    }
    // a request that nobody picks up: the host process never got to run, or hangs. waiting for ever
    // looked like a dead key.
    void check_stuck() {
        const uint64_t now = Timer::GetRealMs64();
        if (!g_req_start || !g_req_ms || now - g_req_ms < 8000 || (g_beat_ms && now - g_beat_ms < 8000)) return;
        g_req_start = 0;
        refuse("Kurono's Linux host process does not answer. Restart the computer");
    }

    // LXSETUP.CFG puts this distro on its own partition and that partition is not
    // usable: say so instead of blaming a missing image file
    bool part_missing(const VMHost::DistroDesc* dd) {
        const char* why = nullptr;
        const char* who = DiskLog::GuestPartition(nullptr, 0, &why);
        if (forced(FR_PART)) { who = dd->id; why = "not found"; }
        if (!who || !dd || !dd->id) return false;
        int i = 0; while (who[i] && who[i] == dd->id[i]) i++;
        if (who[i] || dd->id[i]) return false;
        set_err("its Linux partition (KURONO-LINUX) is not usable: ", why ? why : "not found");
        return true;
    }

    // which of the two files is missing, or that it is there and did not load
    void missing_files(const char* k83, const char* i83, const char* kn, const char* in) {
        uint64_t sz = 0;
        const bool k = DiskLog::StatRootFile(k83, &sz) == 0 && sz && !forced(FR_NO_KERNEL);
        const bool i = DiskLog::StatRootFile(i83, &sz) == 0 && sz;
        if (!k) set_err(kn, " is not on the KURONO partition");
        else if (!i) set_err(in, " is not on the KURONO partition");
        else set_err(kn, " is there but could not be loaded (no memory, or a read error)");
    }
    void hv_err() {
        const char* w = Hypervisor::WhyNot();
        set_err(w && w[0] ? w : "the virtual machine could not be created (see the log)");
    }

    bool prepare(int distro, uint32_t ram_mb) {
        Hypervisor::ForceWhyNot(forced(FR_NO_VTX) ? 1 : forced(FR_NO_MEMORY) ? 2 : forced(FR_BAD_KERNEL) ? 3 : 0);
        // the builder formats exactly the image: never the chunked virtual disk behind it
        Hypervisor::SetDiskVirtualGb(distro == VMHost::DISTRO_BUILDER ? 0u : (uint32_t)VMHost::DiskGb());
        // the debian cloud kernel has no mp support, so it gets one vcpu. a kurono guest stays on one
        // vcpu unless started with --cpus N, which builds a madt. debian now boots a stock kernel with
        // MPPARSE and takes the same vcpu and madt path as alpine.
        const bool threads = Hypervisor::ThreadsWanted();
        int ncpu = g_fixed ? 1
                 : distro == VMHost::DISTRO_KURONO ? g_kg_cpus : threads ? VMHost::ThreadCpus() : g_smp;
        // parallel vcpus run on the host cpus kurono.vm.smp=N reserved at boot:
        // no more than that
        if (!threads && distro == VMHost::DISTRO_KURONO && VMHost::Par() && ncpu > VMHost::ParCpus()) ncpu = VMHost::ParCpus();
        VmTrace::Plan(ncpu);
        Hypervisor::SetGuestCpus(ncpu);
        g_guest_hv_bit = distro == VMHost::DISTRO_KURONO;
        // dynamic mode backs host frames on first touch, but a guest with a passed-through device gets
        // its ram up front, and so does an smp kurono guest. debian with kurono.vm.pt or kurono.vm.gpu
        // follows the same rule, because a lazy chunk can be freed while the device still writes to it.
        bool pt_guest = PCIPassthrough::ReservedCount() && (distro == VMHost::DISTRO_KURONO || distro == VMHost::DISTRO_DEBIAN);
        GuestMemoryManager::SetLazy(!g_fixed && !pt_guest && !(distro == VMHost::DISTRO_KURONO && ncpu > 1 && !WorkGuest::Wanted()));   // the workshop's guest: 1 GB up front took 9 s
        if (!g_out) {
            g_out = (char*)KernelHeap::Alloc(SCROLL);
            if (!g_out) { set_err("no memory for the guest console"); return false; }
            for (uint32_t i = 0; i < SCROLL; i++) g_out[i] = 0;
            g_out_head = 0;
        }
        g_agent_ready = false;
        g_agent_ll = 0; g_agent_last[0] = 0;
        g_mll = 0;
        // 256 kb of the guest console per boot reaches the kernel log and KURONO.LOG; 16 kb
        // ran out during an early package add and left a later failure with no trace.
        // kurono.vmlog=1 mirrors everything.
        g_mirror_budget = 262144;
        GuestConsole::SetSink(0, console_sink);
        GuestConsole::SetSink(1, console_sink);
        GuestConsole::SetSink(2, WLBridge::OnGuestBytes);
        GuestConsole::SetSink(3, VAudio::OnGuestBytes);
        GuestConsole::SetFlow(3, VAudio::CanAccept);
        WLBridge::Reset();
        VAudio::Reset();
        GuestConsole::ReleaseAll();
        if (distro == VMHost::DISTRO_KURONO) {
            KVFS::Mkdirs("/home/user/vmshare");
            KVFS::WriteFile(KGUEST_LOG, "", 0);   // a fresh log per guest boot
            const uint8_t* img = nullptr; uint64_t isz = 0; uint8_t* owned = nullptr;
            if (g_kg_src[0] == '/') {
                KVFSNode* nd = VfsWalk::OnMount(g_kg_src) || !KVFS::Exists(g_kg_src) ? nullptr : KVFS::Resolve(g_kg_src);
                if (nd && nd->content && nd->size > 64) { img = nd->content; isz = nd->size; }
                else {
                    // a kernel image under a mounted prefix (e.g. /home) has no
                    // KVFS node: read it through the forwarded copy API.
                    KVFSStatInfo si;
                    if (KVFS::StatInfo(g_kg_src, &si, false) == KVFS_OK && si.type == KVFS_FILE &&
                        si.size > 64 && si.size < (512ull << 20)) {
                        owned = (uint8_t*)KernelHeap::Alloc((size_t)si.size);
                        if (owned) {
                            int r = KVFS::ReadFile(g_kg_src, owned, (uint32_t)si.size);
                            if (r > 0) { img = owned; isz = (uint64_t)r; }
                        }
                    }
                }
            } else {
                uint64_t fsz = 0;
                if (DiskLog::StatRootFile(g_kg_src, &fsz) == 0 && fsz > 64 && fsz < (512ull << 20)) {
                    owned = (uint8_t*)KernelHeap::Alloc(fsz);
                    if (owned && DiskLog::ReadRootFile(g_kg_src, owned, fsz, nullptr) == 0) { img = owned; isz = fsz; }
                }
            }
            if (!img) {
                if (owned) KernelHeap::Free(owned);
                set_err("kurono guest: the kernel image was not found (vfs path or KURONO root 8.3 name)");
                return false;
            }
            bool ok = Hypervisor::PrepareMultiboot2Guest(img, isz, g_kg_cmd, ram_mb);
            if (owned) KernelHeap::Free(owned);
            if (!ok) { set_err("the hypervisor could not boot the kurono image (see the serial log)"); return false; }
            g_cur_ram = ram_mb;
            return true;
        }
        if (distro == VMHost::DISTRO_BUILDER) {
            Hypervisor::SetLinuxGuestProfile(LINUX_GUEST_ALPINE);
            LinuxGuestSpec sp = {};
            sp.name = "builder";
            sp.single_lapic = Hypervisor::ThreadsWanted() && !Hypervisor::HasFlag("kurono.vm.x2apic=0");
            sp.kernel = g_bld.kernel;
            sp.kernel_size = g_bld.kernel_size;
            sp.initrd = g_bld.initrd;
            sp.initrd_size = g_bld.initrd_size;
            if (!sp.kernel || !sp.initrd) { set_err("builder: no kernel or initramfs"); return false; }
            int why = DiskLog::GuestImage(g_bld_img, nullptr, nullptr);
            if (why != 0) {
                set_err("builder: the target image ", why == 2 ? "is fragmented" : "is not in the KURONO partition root");
                return false;
            }
            DiskLog::ArmGuestImage(g_bld_img, &sp.disk_lba, &sp.disk_bytes);
            sp.disk_id = "kurono-builder";
            sp.no_chunks = true;   // mkfs must see the image, never a grown virtual disk
            // the alpine guest's base line (its console on hvc0, where the
            // caller reads the builder's progress), then the caller's own
            static char cl[640];
            int n = 0;
            const char* base = ncpu > 1 || sp.single_lapic
                ? "console=hvc0 loglevel=4 panic=5 nokaslr noapic acpi=off i8042.noaux i8042.nokbd "
                : "console=hvc0 loglevel=4 panic=5 nokaslr noapic nolapic nosmp acpi=off i8042.noaux i8042.nokbd ";
            for (const char* q = base; *q && n < (int)sizeof(cl) - 1; q++) cl[n++] = *q;
            for (const char* q = g_bld_cmd; *q && n < (int)sizeof(cl) - 1; q++) cl[n++] = *q;
            cl[n] = 0;
            sp.cmdline = cl;
            sp.ram_mb = ram_mb;
            g_cur_ram = ram_mb;
            sp.net = true;
            sp.gpu = false;
            if (!Hypervisor::PrepareLinuxGuest(sp)) { set_err("the hypervisor could not create the builder vm (see the serial log)"); return false; }
            return true;
        }
        if (distro == VMHost::DISTRO_DEBIAN) {
            const VMHost::DistroDesc* dd = VMHost::GetDistro(distro);
            const uint8_t* k = KAsset::Data(dd->kernel83, nullptr, nullptr);
            uint32_t ks = KAsset::Size(dd->kernel83, nullptr, nullptr);
            const uint8_t* r = KAsset::Data(dd->initrd83, nullptr, nullptr);
            uint32_t rs = KAsset::Size(dd->initrd83, nullptr, nullptr);
            VmTrace::Stage("Debian files",ks,rs);
            if (!k || !ks || !r || !rs) {
                missing_files("DEBKERN BIN", "DEBINIT BIN", "DEBKERN.BIN", "DEBINIT.BIN");
                return false;
            }
            int why = DiskLog::GuestImage(dd->image83, nullptr, nullptr);
            if (why != 0) {
                if (part_missing(dd)) return false;
                set_err(dd->image_name, why == 2 ? " is fragmented (recreate it on an empty partition)"
                                                 : " not found in the KURONO partition root");
                return false;
            }
            if (!Hypervisor::DebianPrepare(ram_mb, g_debug)) {
                hv_err();
                return false;
            }
            g_cur_ram = ram_mb;
            return true;
        }
        if (distro == VMHost::DISTRO_OWN) {
            Hypervisor::SetLinuxGuestProfile(LINUX_GUEST_ALPINE);
            LinuxGuestSpec sp = {};
            static char why[200];
            if (ram_mb < 1024) ram_mb = 1024;   // a whole installed system
            sp.single_lapic = Hypervisor::ThreadsWanted() && !Hypervisor::HasFlag("kurono.vm.x2apic=0");
            if (!OwnLinux::Prepare(&sp, ncpu, g_debug, why, sizeof(why))) { set_err(why); return false; }
            sp.ram_mb = ram_mb;
            g_cur_ram = ram_mb;
            bool ok = Hypervisor::PrepareLinuxGuest(sp);
            OwnLinux::AfterLoad();   // kernel and initramfs are in guest ram now
            if (!ok) { OwnLinux::Teardown(); hv_err(); return false; }
            return true;
        }
        const VMHost::DistroDesc* dd = VMHost::GetDistro(distro);
        Hypervisor::SetLinuxGuestProfile(LINUX_GUEST_ALPINE);
        const char* img83 = dd->image83;          // 11 chars, space padded
        LinuxGuestSpec sp = {};
        sp.name = "alpine";
        sp.kernel = alpine_kernel_data();
        sp.kernel_size = alpine_kernel_size();
        sp.initrd = alpine_initramfs_data();
        sp.initrd_size = alpine_initramfs_size();
        VmTrace::Stage("Alpine files",sp.kernel_size,sp.initrd_size);
        if (!sp.kernel || !sp.initrd || forced(FR_NO_KERNEL)) { missing_files("ALPKERN BIN", "ALPINIT BIN", "ALPKERN.BIN", "ALPINIT.BIN"); return false; }
        int why = forced(FR_NO_IMAGE) || forced(FR_PART) ? 1 : forced(FR_FRAGMENTED) ? 2 : DiskLog::GuestImage(img83, nullptr, nullptr);
        if (why != 0) {
            if (part_missing(dd)) return false;
            set_err(dd->image_name, why == 2 ? " is fragmented (recreate it on an empty partition)"
                                             : " not found in the KURONO partition root");
            return false;
        }
        DiskLog::ArmGuestImage(img83, &sp.disk_lba, &sp.disk_bytes);
        sp.disk_id = "kurono-alpine";
        VmTrace::Stage("Alpine disk armed",sp.kernel_size,sp.initrd_size);
        sp.single_lapic = threads && !Hypervisor::HasFlag("kurono.vm.x2apic=0");
        sp.cmdline = ncpu > 1 || sp.single_lapic
            ? (g_debug
                ? "console=ttyS0 console=hvc0 kroot=/dev/vda loglevel=7 panic=5 nokaslr noapic acpi=off i8042.noaux i8042.nokbd"
                : "console=hvc0 kroot=/dev/vda loglevel=4 panic=5 nokaslr noapic acpi=off i8042.noaux i8042.nokbd")
            : (g_debug
                ? "console=ttyS0 console=hvc0 kroot=/dev/vda loglevel=7 panic=5 "
                  "nokaslr noapic nolapic nosmp acpi=off i8042.noaux i8042.nokbd"
                : "console=hvc0 kroot=/dev/vda loglevel=4 panic=5 nokaslr noapic nolapic nosmp acpi=off "
                  "i8042.noaux i8042.nokbd");
        sp.ram_mb = ram_mb;
        g_cur_ram = ram_mb;
        sp.net = true;
        sp.gpu = false;
        if (!Hypervisor::PrepareLinuxGuest(sp)) { hv_err(); return false; }
        return true;
    }

    void teardown() {
        // Stop the producers before freeing their console, window and audio buffers.
        if (WorkGuest::Wanted()) { pump_com1(); WorkGuest::BeforeTeardown(); }   // its last words are in guest memory
        Hypervisor::DestroyVM();
        pump_com1();
        WorkGuest::AfterTeardown();
        WLBridge::Reset();            // the guest's windows close with it
        VAudio::Reset();              // and its mixer stream is freed
        GuestConsole::ReleaseAll();   // four 256 kb console rings
        OwnLinux::Teardown();         // my linux: overlay saved and closed, partition protected again
        g_agent_ready = false;
    }

    void stop_now(const char* why, bool failure = true) {
        VmTrace::End(why, failure);
        WorkGuest::Ending(why);
        SerialLogger::Log("[vmcpu] guest kernel fault lines this run: "); SerialLogger::LogDec((int)g_faults); SerialLogger::Log("\r\n");
        g_faults = 0; g_fll = 0;
        SerialLogger::Log("[vmhost] guest stopped: ");
        SerialLogger::Log(why);
        SerialLogger::Log("\r\n");
        teardown();
    }

    // sched=2: the vm host runs beside linux and, with kurono.svccpu, on its own cpu. the hypervisor
    // takes kls around the device tick and guest exits that reach linux state. this guard covers
    // only the pumps after a slice: com1, wayland bridge, audio bridge, taken before ParLock.
    struct HostKls {
        bool held = false;
        void enter() { if (!held && Scheduler::SchedV2()) { LinuxSyscall::LayerLock(); held = true; } }
        void leave() { if (held) { LinuxSyscall::LayerUnlock(); held = false; } }
        ~HostKls() { leave(); }
    };

    // kurono.kp.fill=N: idle kernel processes up to N in the table, the laptop has 64 here
    void fill_table() {
        const int want = (int)Hypervisor::FlagNum("kurono.kp.fill", 0);
        while (Scheduler::KernelProcCount() < want) {
            const int b = Scheduler::KernelProcCount();
            Scheduler::SpawnKernelProcess("filler", [] { for (;;) Scheduler::SleepMs(60000); }, PRIO_LOW, 16, 16);
            if (Scheduler::KernelProcCount() == b) break;
        }
    }

    void host_entry() {
        Hypervisor::SetOwner(Scheduler::GetCurrentProcess());
        g_hv_foreign_destroy = VMHost::Kill;
        // vmx state is per cpu: remember where the vm was created and never run
        // it anywhere else (kernel processes stay on the bsp; if that ever
        // changes, the vm is torn down instead of resuming a foreign vmcs)
        // (kurono.svccpu homes this proc on the vm cpu for good, so the guard
        // below never fires there.)
        for (;;) {
            HostKls ks;
            g_beat_ms = Timer::GetRealMs64();
            WorkGuest::Tick();
            if (forced(FR_NO_ANSWER)) { g_beat_ms = 0; Scheduler::SleepMs(50); continue; }
            if (g_start_at && Timer::GetRealMs64() >= g_start_at) {
                g_start_at = 0;
                if (!VMHost::Enabled()) refuse("Linux is turned off in Settings > Linux");
                if (VMHost::Enabled() && (g_state == VMHost::VMH_OFF || g_state == VMHost::VMH_FAILED)) g_req_start = 1;
            }
            if (g_restart && (g_state == VMHost::VMH_OFF || g_state == VMHost::VMH_FAILED) && !g_req_stop) {
                g_restart = 0;
                // the distro chosen in settings since the last start
                if (VMHost::Enabled()) { g_req_ram = 0; g_req_distro = VMHost::SelectedDistro(); g_req_start = 1; g_req_ms = Timer::GetRealMs64(); }
                else refuse("Linux is turned off in Settings > Linux");
            }
            if (g_req_kill) {
                g_req_kill = 0; g_req_stop = 0; g_restart = 0;
                if (g_state != VMHost::VMH_OFF) { stop_now("killed"); g_state = VMHost::VMH_OFF; }
            }
            if (g_req_start && (g_state == VMHost::VMH_OFF || g_state == VMHost::VMH_FAILED)) {
                g_state = VMHost::VMH_STARTING;
                g_req_start = 0;
                g_distro = g_req_distro;
                uint32_t ram = g_req_ram ? g_req_ram : VMHost::ConfiguredRamMb();
                VmTrace::Begin(ram);
                SerialLogger::Log("[vmhost] starting ");
                SerialLogger::Log(VMHost::DistroName());
                SerialLogger::Log(" guest, ");
                SerialLogger::LogDec((int)ram);
                SerialLogger::Log(" MB\r\n");
                g_err = "";
                g_loop_stopped = false;
                g_vm_cpu = SMP::CpuIndex();   // no cpuid in every loop: the id does not change
                fill_table();
                if (VMM::GetType() == VIRT_NONE) VMM::Init();
                bool amd = (VMM::GetType() == VIRT_AMD_SVM && !VMM::GuestsAllowed()) || forced(FR_AMD);
                if (amd) set_err("Kurono cannot run Linux guests on AMD processors yet");
                bool under = (Hyper::Active() && !Hyper::Guests()) || forced(FR_UNDER);   // vt-x is taken by the layer below
                if (under) set_err("This start of the hypervisor runs no guests (boot option kurono.hyper.vm=0)");
                bool prep = !amd && !under && prepare(g_distro, ram);
                // the builder's kernel and initramfs were copied into guest ram: the
                // caller's buffers are not needed past this point, never keep them
                if (g_distro == VMHost::DISTRO_BUILDER) { g_bld.kernel = nullptr; g_bld.initrd = nullptr; }
                if (prep) {
                    g_start_ms = Timer::GetRealMs64();
                    VmTrace::Running();
                    g_gen++;
                    g_state = VMHost::VMH_RUNNING;
                    SerialLogger::Log("[vmhost] guest running\r\n");
                } else {
                    VmTrace::End(g_distro == VMHost::DISTRO_ALPINE && g_err[0] ? g_err : "start failed",true);
                    teardown();
                    g_state = VMHost::VMH_FAILED;
                    if (!g_err[0]) set_err("start failed");
                    SerialLogger::Log("[vmhost] start refused: ");
                    SerialLogger::Log(g_err);
                    SerialLogger::Log("\r\n");
                }
            }
            if (g_req_stop) {
                g_req_stop = 0;
                if (g_state == VMHost::VMH_RUNNING) {
                    g_state = VMHost::VMH_STOPPING;
                    g_stop_ms = Timer::GetRealMs64();
                    g_stop_sent = false;
                    g_stop_resend_ms = g_stop_ms;
                    g_last_stop_forced = false;
                    SerialLogger::Log("[vmhost] stop requested: asking ");
                    SerialLogger::Log(VMHost::DistroName());
                    if (g_distro == VMHost::DISTRO_KURONO) {
                        // a kurono guest has no guest agent, so nothing will shut it down cleanly.
                        SerialLogger::Log(" to stop: no guest agent, forcing\r\n");
                        g_stop_ms = 0;
                    } else if (g_agent_ready) {
                        VMHost::AgentSend("poweroff");
                        g_stop_sent = true;
                        g_stop_sent_ms = g_stop_ms;
                        SerialLogger::Log(" to power off through its agent (forced after 30 s)\r\n");
                    } else if (g_stop_legacy || (g_start_ms && g_stop_ms - g_start_ms > 60000)) {
                        // the guest has run for a minute with no agent, so the agent is not coming.
                        SerialLogger::Log(g_stop_legacy ? ": no guest agent up, forcing\r\n" : ": no guest agent after a minute, forcing\r\n");
                        g_stop_ms = 0;
                    } else {
                        // while booting, the poweroff is sent as soon as the agent says hello.
                        SerialLogger::Log(" to power off once its agent is up (the 30 s start then)\r\n");
                    }
                } else if (g_state == VMHost::VMH_FAILED) {
                    g_state = VMHost::VMH_OFF;
                }
            }
            if (g_state == VMHost::VMH_STOPPING && g_stop_ms) {
                uint64_t now = Timer::GetRealMs64();
                if (!g_stop_sent && g_agent_ready) {
                    VMHost::AgentSend("poweroff");
                    g_stop_sent = true;
                    g_stop_sent_ms = now;
                    g_stop_resend_ms = now;
                    SerialLogger::Log("[vmhost] guest agent up: poweroff sent\r\n");
                } else if (!g_stop_legacy && g_stop_sent && now - g_stop_resend_ms >= STOP_RESEND_MS && now - g_stop_sent_ms < (g_distro == VMHost::DISTRO_OWN ? STOP_TIMEOUT_OWN_MS : STOP_TIMEOUT_MS)) {
                    // a line the agent never read (busy in a sync call, or the ring full) costs the whole
                    // timeout. asking again costs nothing.
                    VMHost::AgentSend("poweroff");
                    g_stop_resend_ms = now;
                    SerialLogger::Log("[vmhost] guest still up ");
                    SerialLogger::LogDec((int)((now - g_stop_ms) / 1000));
                    SerialLogger::Log(" s after the poweroff request, asking again\r\n");
                }
            }
            // a guest that is still booting gets the whole limit once its agent can hear the request.
            // a guest whose agent has not come up 3 minutes after the start is not going to get one.
            if (g_state == VMHost::VMH_STOPPING && (g_stop_ms == 0 ||
                    (g_stop_sent ? Timer::GetRealMs64() - g_stop_sent_ms > (g_distro == VMHost::DISTRO_OWN ? STOP_TIMEOUT_OWN_MS : STOP_TIMEOUT_MS)
                                 : Timer::GetRealMs64() - g_start_ms > 180000))) {
                g_last_stop_forced = true;
                SerialLogger::Log(g_stop_ms ? (g_distro == VMHost::DISTRO_OWN ? "[vmhost] clean shutdown timed out after 90 s: forcing the guest off\r\n" : "[vmhost] clean shutdown timed out after 30 s: forcing the guest off\r\n")
                                            : "[vmhost] forced stop (no clean shutdown possible)\r\n");
                stop_now(g_stop_ms ? "poweroff timed out, forced" : "forced (no guest agent)");
                g_state = VMHost::VMH_OFF;
            }
            if ((g_state == VMHost::VMH_RUNNING || g_state == VMHost::VMH_STOPPING) && SMP::CpuIndex() != g_vm_cpu) {
                SerialLogger::Log("[vmhost] host thread moved to another cpu, vm dropped\r\n");
                VmTrace::End("host thread migrated",true);
                set_err("the vm host thread migrated cpus");
                g_state = VMHost::VMH_FAILED;
                g_agent_ready = false;
                continue;
            }
            if (g_state == VMHost::VMH_RUNNING || g_state == VMHost::VMH_STOPPING) {
                bool idle = false;
                uint64_t t = Timer::GetRealMs64();
                if (VmHostKlsGlobal()) ks.enter();   // revert: the old shape, one kls hold across the whole slice
                VMState st = Hypervisor::RunSlice(3000, &idle);   // takes kls itself, per tick and per exit that needs it
                // with the vcpus on their own threads this loop comes by every millisecond, mostly for
                // nothing: the big kernel lock only when a pump has something to move
                if (!Hypervisor::Threads() || Hypervisor::HasSerialOutput() || WorkGuest::HasLog() || WLBridge::HasWork() || VAudio::HasWork()) {
                ks.enter();                 // the pumps: kls first, then the vm lock
                Hypervisor::ParLock();      // parallel vcpus: the pumps touch device state the ap threads' exits use
                pump_com1();
                WLBridge::Poll();
                VAudio::Pump();
                Hypervisor::ParUnlock();
                ks.leave();
                }
                g_slices++;
                if (idle) g_idle_slices++;
                g_run_us += (Timer::GetRealMs64() - t) * 1000;
                if (st != VM_STATE_RUNNING && st != VM_STATE_PAUSED) {
                    ks.leave();
                    if (st == VM_STATE_REBOOTING && g_distro == VMHost::DISTRO_BUILDER) {
                        // the builder never reboots on purpose (panic=5 does): it is over
                        stop_now("builder rebooted");
                        set_err("the builder vm rebooted (a guest kernel panic?)");
                        g_state = VMHost::VMH_FAILED;
                        continue;
                    }
                    if (st == VM_STATE_REBOOTING && g_state == VMHost::VMH_RUNNING) {
                        // a guest that panics reboots (panic=5); one that keeps
                        // doing it is stopped instead of looping forever
                        uint64_t now = Timer::GetRealMs64();
                        for (int k = 3; k > 0; k--) g_reboot_ms[k] = g_reboot_ms[k - 1];
                        g_reboot_ms[0] = now;
                        g_reboots++;
                        if (g_reboot_ms[3] && now - g_reboot_ms[3] < 120000) {
                            stop_now("rebooting in a loop");
                            set_err("the guest rebooted 4 times in 2 minutes (kernel panic?), stopped");
                            g_state = VMHost::VMH_FAILED;
                            g_loop_stopped = true;
                            g_restart = 0;
                            for (auto& t : g_reboot_ms) t = 0;
                            continue;
                        }
                        if (g_stop_on_reboot) {
                            // ktest: a reboot (a guest panic restarts it) ends the
                            // run; a restart would have wiped the log that holds
                            // the panic
                            stop_now("guest rebooted");
                            set_err("the guest rebooted (a kernel panic restarts it)");
                            g_state = VMHost::VMH_FAILED;
                            g_restart = 0;
                            continue;
                        }
                        stop_now("reboot",false);
                        g_state = VMHost::VMH_OFF;
                        g_req_start = 1;
                        continue;
                    }
                    if (st == VM_STATE_REBOOTING && g_state == VMHost::VMH_STOPPING) {
                        // asked to power off, it restarted instead (a poweroff that fell back to a
                        // reboot): that is the stop that was wanted, not a crash
                        stop_now("rebooted while shutting down, treated as off",false);
                        g_state = VMHost::VMH_OFF;
                        continue;
                    }
                    bool clean = (st == VM_STATE_HALTED);
                    if (clean && g_state == VMHost::VMH_STOPPING) {
                        SerialLogger::Log("[vmhost] clean shutdown: the guest powered itself off in ");
                        SerialLogger::LogDec((int)((Timer::GetRealMs64() - g_stop_ms) / 1000));
                        SerialLogger::Log(" s\r\n");
                    }
                    stop_now(clean ? "powered off" : "crashed", !clean);
                    if (!clean) set_err("the guest crashed (triple fault or fatal exit, see the serial log)");
                    g_state = clean ? VMHost::VMH_OFF : VMHost::VMH_FAILED;
                    continue;
                }
                if (g_debug && Timer::GetRealMs64() - g_hb_ms > 5000) {
                    g_hb_ms = Timer::GetRealMs64();
                    const VMStats& vs = Hypervisor::GetStats();
                    SerialLogger::Log("[vmhost] hb exits="); SerialLogger::LogDec((int)vs.total_exits);
                    SerialLogger::Log(" io="); SerialLogger::LogDec((int)vs.io_exits);
                    SerialLogger::Log(" mmio="); SerialLogger::LogDec((int)vs.mmio_exits);
                    SerialLogger::Log(" irq="); SerialLogger::LogDec((int)vs.irq_injections);
                    SerialLogger::Log(" slices="); SerialLogger::LogDec((int)g_slices);
                    SerialLogger::Log(" idle="); SerialLogger::LogDec((int)g_idle_slices);
                    SerialLogger::Log(" con="); SerialLogger::LogDec((int)GuestConsole::BytesOut(0));
                    SerialLogger::Log(" rip=0x"); SerialLogger::LogHex64(Hypervisor::GuestRIP());
                    {   // interrupt plumbing: the pic and the lapic as the guest left them
                        VirtualPIC& mp = VirtualDevices::GetMasterPIC();
                        SerialLogger::Log(" pic imr="); SerialLogger::LogHex(mp.imr);
                        SerialLogger::Log(" irr="); SerialLogger::LogHex(mp.irr);
                        SerialLogger::Log(" isr="); SerialLogger::LogHex(mp.isr);
                        SerialLogger::Log(" base="); SerialLogger::LogHex(mp.vector_base);
                        SerialLogger::Log(" lapic en="); SerialLogger::LogDec(VLapic::Enabled(0) ? 1 : 0);
                        SerialLogger::Log(" lvt_t="); SerialLogger::LogHex(VLapic::Read(0, 0x320));
                        SerialLogger::Log(" t_init="); SerialLogger::LogHex(VLapic::Read(0, 0x380));
                        SerialLogger::Log(" svr="); SerialLogger::LogHex(VLapic::Read(0, 0xF0));
                        PITChannel& c0 = VirtualDevices::GetPIT().channels[0];
                        SerialLogger::Log(" pit0 rl="); SerialLogger::LogDec(c0.reload_value);
                        SerialLogger::Log(" mode="); SerialLogger::LogDec(c0.mode);
                        SerialLogger::Log(" null="); SerialLogger::LogDec(c0.null_count ? 1 : 0);
                        SerialLogger::Log(" gate="); SerialLogger::LogDec(c0.gate ? 1 : 0);
                        SerialLogger::Log(" hpetleg="); SerialLogger::LogDec(VirtualDevices::GetHPET().legacy_route ? 1 : 0);
                        SerialLogger::Log(" ticks="); SerialLogger::LogDec((int)Hypervisor::GetStats().tick_count);
                        uint64_t rf, in, ij, pc;
                        Hypervisor::GuestIrqState(&rf, &in, &ij, &pc);
                        SerialLogger::Log(" rflags="); SerialLogger::LogHex((uint32_t)rf);
                        SerialLogger::Log(" intr="); SerialLogger::LogHex((uint32_t)in);
                        SerialLogger::Log(" inj="); SerialLogger::LogHex((uint32_t)ij);
                        SerialLogger::Log(" proc="); SerialLogger::LogHex((uint32_t)pc);
                        SerialLogger::Log(" halted="); SerialLogger::LogDec(Hypervisor::IsGuestHalted() ? 1 : 0);
                    }
                    SerialLogger::Log("\r\n");
                    Hypervisor::DumpSmp();
                }
                {   // the balloon follows the host's free memory
                    static uint64_t s_bal = 0;
                    if (Timer::GetRealMs64() - s_bal >= 1000) {
                        s_bal = Timer::GetRealMs64();
                        Hypervisor::ParLock(); VBalloon::Tick(); Hypervisor::ParUnlock();
                    }
                }
                if (Timer::GetRealMs64() - g_mem_log_ms > 30000) {
                    g_mem_log_ms = Timer::GetRealMs64();
                    SerialLogger::Log("[vmmem] guest "); SerialLogger::LogDec((int)g_cur_ram);
                    SerialLogger::Log(" MB, resident "); SerialLogger::LogDec((int)(GuestMemoryManager::ResidentBytes() >> 20));
                    SerialLogger::Log(" MB (lazy="); SerialLogger::LogDec(GuestMemoryManager::IsLazy() ? 1 : 0);
                    SerialLogger::Log(" reported "); SerialLogger::LogDec((int)(VBalloon::ReleasedBytes() >> 20)); SerialLogger::Log(" MB in "); SerialLogger::LogDec((int)VBalloon::Reports());
                    if (VBalloon::TargetMb() || VBalloon::InflatedBytes()) { SerialLogger::Log(", balloon "); SerialLogger::LogDec((int)VBalloon::HeldMb()); SerialLogger::Log("/"); SerialLogger::LogDec((int)VBalloon::TargetMb()); SerialLogger::Log(" MB, took "); SerialLogger::LogDec((int)(VBalloon::InflatedBytes() >> 20)); SerialLogger::Log(" MB"); }
                    SerialLogger::Log("), host free "); SerialLogger::LogDec((int)(PMM::GetFreeMemory() >> 20));
                    SerialLogger::Log(" MB\r\n");
                    if (Hypervisor::Threads()) { Hypervisor::VcpuStats(); VBlk::AsyncStats(); }
                }
                ks.leave();
                if (idle) Scheduler::SleepMs(Hypervisor::HostSleepMs()); else Scheduler::YieldNow();
            } else {
                ks.leave();
                WLBridge::Sweep();
                Scheduler::SleepMs(20);
            }
        }
    }
}

#include "vm_trace.inc"

static void test_entry();
static void switch_test_entry();
static char g_testcmds[900];
static void refuse_test_entry();
void VMHost::Init() {
    if (g_proc) return;
    if (Hypervisor::HasFlag("kurono.kp.fillfirst=1")) fill_table();   // the laptop's case: no slot even for this one
    g_proc = Scheduler::SpawnKernelProcess("vmhost", host_entry, PRIO_NORMAL, 64, 256);
    GuestSync::Start();   // hands each guest the current wayland proxy
    if (!Scheduler::KernelProcListed(g_proc)) g_proc = nullptr;       // the table was full: it never runs, Start says so
    if (g_testcmds[0]) Scheduler::SpawnKernelProcess("vmtest", test_entry, PRIO_NORMAL, 64, 256);   // test rig
    if (g_switchtest) Scheduler::SpawnKernelProcess("vmswitch", switch_test_entry, PRIO_NORMAL, 64, 256);   // test rig
}

bool VMHost::Start(int distro, uint32_t ram_mb) {
    // settings > linux turned off: nothing starts the vm
    if (!Enabled() || forced(FR_LINUX_OFF)) return refuse("Linux is turned off in Settings > Linux");
    if (distro < 0 || distro >= g_distro_count) distro = DISTRO_ALPINE;
    // the host is a kernel process; the kurono.cli=1 boot shell runs before the
    // scheduler, so nothing would ever run it there
    if (!Scheduler::IsPreemptiveKernelSchedulerActive() || forced(FR_NO_SCHED)) return refuse("Linux needs the desktop; this is the text mode boot");
    Init();
    if (!g_proc || forced(FR_TABLE_FULL)) return refuse("Kurono has no room for another kernel process. Restart the computer");
    check_stuck();
    if (g_state == VMH_STOPPING) return refuse(GetDistro(g_distro)->name, " is still shutting down, try again in a moment", false);
    if (g_state != VMH_OFF && g_state != VMH_FAILED)
        return refuse(g_distro == DISTRO_BUILDER ? "Linux is still being set up" : g_distro == DISTRO_KURONO ? "a Kurono guest is running" : GetDistro(g_distro)->name,
                      g_distro == DISTRO_BUILDER ? ", wait until that is done" : g_distro == DISTRO_KURONO ? ", stop it first (vm kill)" : g_state == VMH_STARTING ? " is already starting" : " is already running", false);
    if (g_req_start) return true;                 // asked for already, on its way
    if (ram_mb && ram_mb < 128) ram_mb = 128;
    if (ram_mb > GUEST_MAX_RAM_MB) ram_mb = GUEST_MAX_RAM_MB;
    g_req_distro = distro;
    g_req_ram = ram_mb;
    g_req_ms = Timer::GetRealMs64();
    g_req_stop = 0; g_start_at = 0;               // a stop from before this start is not meant for it
    g_err = "";
    if (g_state == VMH_FAILED) g_state = VMH_OFF;
    g_req_start = 1;
    SerialLogger::Log("[vmhost] start asked for: "); SerialLogger::Log(GetDistro(distro)->id); SerialLogger::Log("\r\n");
    return true;
}

void VMHost::StopOnReboot(bool on) { g_stop_on_reboot = on; }
bool VMHost::StartKurono(const char* src, uint32_t ram_mb, const char* cmdline, int cpus) {
    g_kg_cpus = cpus < 1 ? 1 : (cpus > 8 ? 8 : cpus);
    if (!src || !*src) { set_err("kurono guest: no image given"); return false; }
    if (!Scheduler::IsPreemptiveKernelSchedulerActive()) { set_err("the background vm needs the kernel scheduler"); return false; }
    Init();
    if (g_state != VMH_OFF && g_state != VMH_FAILED) { set_err("a guest is already running (vm stop first)"); return false; }
    int n = 0;
    while (src[n] && n < (int)sizeof(g_kg_src) - 1) { g_kg_src[n] = src[n]; n++; }
    g_kg_src[n] = 0;
    n = 0;
    while (cmdline && cmdline[n] && n < (int)sizeof(g_kg_cmd) - 1) { g_kg_cmd[n] = cmdline[n]; n++; }
    g_kg_cmd[n] = 0;
    if (!ram_mb) ram_mb = 1024;
    if (ram_mb < 256) ram_mb = 256;
    if (ram_mb > GUEST_MAX_LOW_MB) ram_mb = GUEST_MAX_LOW_MB;
    if (g_state == VMH_FAILED) g_state = VMH_OFF;   // the last one's end is not this one's
    g_req_distro = DISTRO_KURONO;
    g_req_ram = ram_mb;
    g_req_start = 1;
    return true;
}

bool VMHost::StartBuilder(const BuilderSpec& spec) {
    if (!spec.kernel || !spec.kernel_size || !spec.initrd || !spec.initrd_size || !spec.image83) {
        set_err("builder: missing kernel, initramfs or image"); return false;
    }
    if (!Scheduler::IsPreemptiveKernelSchedulerActive()) { set_err("the background vm needs the kernel scheduler"); return false; }
    Init();
    if (g_state != VMH_OFF && g_state != VMH_FAILED) { set_err("a guest is already running"); return false; }
    g_bld = spec;
    for (int k = 0; k < 11; k++) g_bld_img[k] = spec.image83[k];
    g_bld_img[11] = 0;
    int n = 0;
    while (spec.cmdline && spec.cmdline[n] && n < (int)sizeof(g_bld_cmd) - 1) { g_bld_cmd[n] = spec.cmdline[n]; n++; }
    g_bld_cmd[n] = 0;
    uint32_t ram = spec.ram_mb ? spec.ram_mb : 1536;
    if (ram < 512) ram = 512;
    if (ram > GUEST_MAX_LOW_MB) ram = GUEST_MAX_LOW_MB;
    g_restart = 0; g_start_at = 0;
    g_req_distro = DISTRO_BUILDER;
    g_req_ram = ram;
    g_req_start = 1;
    return true;
}

int VMHost::SnapKurono(const char* png_path, char* msg, int msgmax) {
    auto say = [&](const char* t) { int i = 0; while (t[i] && i < msgmax - 1) { msg[i] = t[i]; i++; } if (msgmax) msg[i] = 0; };
    uint64_t fb = MB2Boot::FramebufferGPA();
    if (g_distro != DISTRO_KURONO || g_state != VMH_RUNNING || !fb) { say("no kurono guest running"); return -1; }
    const int W = (int)MB2Boot::FB_W, H = (int)MB2Boot::FB_H;
    uint32_t fbsz = MB2Boot::FB_PITCH * MB2Boot::FB_H;
    uint8_t* pix = (uint8_t*)KernelHeap::Alloc(fbsz);
    uint8_t* raw = (uint8_t*)KernelHeap::Alloc(PngEncode::RawSize(W, H));
    uint32_t cap = PngEncode::MaxSize(W, H);
    uint8_t* out = (uint8_t*)KernelHeap::Alloc(cap);
    int rc = -1;
    if (pix && raw && out) {
        bool ok = true;
        for (uint32_t o = 0; ok && o < fbsz; o += 65536) {
            uint32_t k = fbsz - o > 65536 ? 65536 : fbsz - o;
            ok = GuestMemoryManager::ReadGuestPhys(fb + o, pix + o, k);
        }
        uint32_t len = ok ? PngEncode::Encode(pix, W, H, MB2Boot::FB_PITCH, 32, raw, out, cap) : 0;
        if (len && png_path[0] != '/') {
            // no leading '/': a new file in the KURONO partition root, readable
            // from the other os after a reboot (NAME.PNG, 8.3)
            char n83[12]; for (int k = 0; k < 11; k++) n83[k] = ' ';
            n83[11] = 0;
            int k = 0, j = 0;
            while (png_path[j] && png_path[j] != '.' && k < 8) { char c = png_path[j++]; n83[k++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
            while (png_path[j] && png_path[j] != '.') j++;
            if (png_path[j] == '.') j++;
            k = 8;
            while (png_path[j] && k < 11) { char c = png_path[j++]; n83[k++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
            int wr = DiskLog::WriteRootFile(n83, out, len);
            if (wr == 0) { say("ok"); rc = (int)len; } else say(DiskLog::RootFileMsg(wr));
        } else if (len && KVFS::WriteFile(png_path, out, len) == KVFS_OK) { say("ok"); rc = (int)len; }
        else say(ok ? "png encode / vfs write failed" : "guest framebuffer read failed");
    } else say("out of memory");
    if (pix) KernelHeap::Free(pix);
    if (raw) KernelHeap::Free(raw);
    if (out) KernelHeap::Free(out);
    return rc;
}

void VMHost::Stop() {
    g_restart = 0; g_start_at = 0;
    if (g_state == VMH_OFF || g_state == VMH_FAILED) {            // nothing runs: a start on its way is called off, a failure is put away
        g_req_start = 0;
        if (g_state == VMH_FAILED) g_state = VMH_OFF;
        SerialLogger::Log("[vmhost] stop asked for, nothing was running\r\n");
        return;
    }
    g_req_stop = 1;
}
bool VMHost::StartPending() { check_stuck(); return g_start_at != 0 || g_restart != 0 || g_req_start != 0; }
void VMHost::Kill() { g_restart = 0; g_start_at = 0; g_req_kill = 1; }
bool VMHost::StopWaitsForBoot() { return g_state == VMH_STOPPING && g_stop_ms && !g_stop_sent; }
VMHost::State VMHost::GetState() { return (State)g_state; }
const char* VMHost::LastError() { return g_err; }
uint32_t VMHost::Generation() { return g_gen; }
void VMHost::SetLogMirror(bool on) { g_mirror = on; }
void VMHost::SetFixedMode(bool on) { g_fixed = on; }
void VMHost::SetDiskGb(int gb) { g_disk_cmdline = gb < 0 ? 0 : (gb > 64 ? 64 : gb); }
int VMHost::DiskGb() {
    if (g_fixed) return 0;
    int gb = g_disk_cmdline >= 0 ? g_disk_cmdline : UIConfig::Int("linux.disk_gb", 16);
    return gb < 0 ? 0 : (gb > 64 ? 64 : gb);
}
void VMHost::SetPar(bool on) { g_par = on; g_smp_explicit = true; }
// vcpus run on schedulable threads (virt/vcpu_run.cpp): one per program cpu, none reserved.
// the guest may use every cpu that is free and costs nothing while it idles.
// kurono.vm.smp=N asks for another number, settings > linux may set a limit, and
// kurono.vm.vcpus=reserved selects the reserved mode.
bool VMHost::ThreadsAllowed() { return !g_fixed; }
int VMHost::ThreadCpus() {
    if (g_smp_explicit) return g_smp;
    const uint32_t n = SMP::OnlineCount();
    int v = 0;
    for (uint32_t c = 1; c < n && c < SMP_MAX_CPUS; c++) if (!Scheduler::IsServiceCpu(c)) v++;
    const int lim = UIConfig::Int("linux.cpus", 0);              // 0 = as many as there are
    if (lim > 0 && v > lim) v = lim;
    return v < 1 ? 1 : (v > HV_MAX_VCPU ? HV_MAX_VCPU : v);
}
void VMHost::AutoSmp(int n) {
    if (!Hypervisor::HasFlag("kurono.vm.vcpus=reserved") && !g_fixed) return;   // nothing to plan
    if (g_smp_explicit || g_fixed || n < 12) return;
    int prog = n - 1 - 3;                      // minus the desktop, io and vm service cpus
    int v = prog / 2; if (v > 4) v = 4;
    if (v < 2) return;
    g_smp = v; g_par = true;
}
bool VMHost::Par() { return g_par && !g_fixed && g_smp > 1; }
int VMHost::ParCpus() { return Par() ? g_smp : 0; }
void VMHost::SetSmp(int n) { g_smp = n < 1 ? 1 : (n > HV_MAX_VCPU ? HV_MAX_VCPU : n); g_smp_explicit = true; }
bool VMHost::Fixed() { return g_fixed; }
void VMHost::SetDebug(bool on) { g_debug = on; if (on) g_mirror = true; }
void VMHost::SetDefaultRam(uint32_t mb) { if (mb >= 128 && mb <= GUEST_MAX_RAM_MB) { g_ram_default = mb; g_ram_cmdline = true; } }

const char* VMHost::StateName() {
    switch (g_state) {
        case VMH_OFF: return "off";
        case VMH_STARTING: return "starting";
        case VMH_RUNNING: return "running";
        case VMH_STOPPING: return "stopping";
        default: return "failed";
    }
}

// "mylinux" never starts with an "a": the shell's alpine fallback (Hypervisor::IsAlpineBooted)
// must never send commands into the user's own system
const char* VMHost::DistroName() { return g_distro == DISTRO_DEBIAN ? "debian" : g_distro == DISTRO_OWN ? "mylinux" : g_distro == DISTRO_KURONO ? "kurono" : g_distro == DISTRO_BUILDER ? "builder" : "alpine"; }

void VMHost::ConsoleWrite(const char* s, int n) {
    // the input ring holds 16 kb; a paste larger than that waits for the guest
    int done = 0, spins = 0;
    while (done < n && spins < 2000) {
        int k = GuestConsole::Write(0, s + done, n - done);
        done += k;
        if (done < n) {
            if (g_state != VMH_RUNNING) break;
            Scheduler::SleepMs(1);
            spins++;
        }
    }
}

int VMHost::ConsoleTryWrite(const char* s, int n) {
    if (g_state != VMH_RUNNING) return 0;
    const int k = GuestConsole::Write(0, s, n);
    return k > 0 ? k : 0;
}

int VMHost::ConsoleRead(uint64_t* cursor, char* buf, int max) {
    if (!g_out) return 0;
    uint64_t head = __atomic_load_n(&g_out_head, __ATOMIC_ACQUIRE);
    uint64_t c = *cursor;
    if (c > head) c = head;
    if (head - c > SCROLL - 4096) c = head - (SCROLL - 4096);   // fell behind: skip ahead
    int n = 0;
    while (c < head && n < max) buf[n++] = g_out[(c++) % SCROLL];
    *cursor = c;
    return n;
}

uint64_t VMHost::ConsoleHead() { return __atomic_load_n(&g_out_head, __ATOMIC_ACQUIRE); }
void VMHost::ConsoleResize(int cols, int rows) { GuestConsole::SetSize(0, cols, rows); }

bool VMHost::AgentReady() { return g_agent_ready && g_state == VMH_RUNNING; }

bool VMHost::AgentSend(const char* line) {
    char b[600]; int n = 0;
    while (line[n] && n < (int)sizeof(b) - 2) { b[n] = line[n]; n++; }
    b[n++] = '\n';
    return GuestConsole::Write(1, b, n) == n;
}

int VMHost::Exec(const char* cmd, char* out, int max, uint32_t timeout_ms, int* rc) {
    if (out && max > 0) out[0] = 0;
    if (rc) *rc = -1;
    if (!cmd || !AgentReady() || !out || max < 2) return -1;
    // one at a time; a second caller waits its turn
    uint64_t t0 = Timer::GetRealMs64();
    while (__atomic_exchange_n(&g_exec_busy, 1, __ATOMIC_ACQUIRE)) {
        if (Timer::GetRealMs64() - t0 > timeout_ms) return -1;
        Scheduler::SleepMs(10);
    }
    static uint32_t s_id = 0;
    g_exec_len = 0; g_exec_out[0] = 0; g_exec_rc = -1; g_exec_done = false;
    g_exec_id = ++s_id;
    // static: Exec runs one at a time (g_exec_busy), and a 4 KB line (kxfer's
    // base64 pieces from vm xprep) does not belong on a kernel stack
    static char line[4400]; int n = 0;
    const char* pre = "exec ";
    while (*pre) line[n++] = *pre++;
    char idb[12]; int k = 0; uint32_t v = g_exec_id;
    do { idb[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) line[n++] = idb[--k];
    line[n++] = ' ';
    for (int i = 0; cmd[i] && n < (int)sizeof(line) - 2; i++) line[n++] = (cmd[i] == '\n') ? ' ' : cmd[i];
    line[n++] = '\n';
    line[n] = 0;
    GuestConsole::Write(1, line, n);   // AgentSend caps a line at 600 bytes
    while (!g_exec_done && Timer::GetRealMs64() - t0 < timeout_ms && GetState() == VMH_RUNNING)
        Scheduler::SleepMs(10);
    bool done = g_exec_done;
    g_exec_id = 0;                  // late lines for this id are dropped from here on
    int len = g_exec_len;
    if (len > max - 1) len = max - 1;
    for (int i = 0; i < len; i++) out[i] = g_exec_out[i];
    out[len] = 0;
    if (rc) *rc = g_exec_rc;
    __atomic_store_n(&g_exec_busy, 0, __ATOMIC_RELEASE);
    return done ? len : -1;
}

bool VMHost::WaitAgent(uint32_t timeout_ms) {
    uint64_t t0 = Timer::GetRealMs64();
    while (!AgentReady()) {
        State st = GetState();
        // a start the host process has not picked up yet is not a failed one
        if ((st == VMH_FAILED || st == VMH_OFF) && !g_req_start) return false;
        if (Timer::GetRealMs64() - t0 > timeout_ms) return false;
        Scheduler::SleepMs(20);
    }
    return true;
}

int VMHost::AgentLastLine(char* buf, int max) {
    int n = 0;
    while (g_agent_last[n] && n < max - 1) { buf[n] = g_agent_last[n]; n++; }
    buf[n] = 0;
    return n;
}

uint32_t VMHost::UptimeMs() { return g_state == VMH_RUNNING ? (uint32_t)(Timer::GetRealMs64() - g_start_ms) : 0; }
uint64_t VMHost::SliceCount() { return g_slices; }

static int app(char* o, int p, int mx, const char* s) { while (*s && p < mx - 1) o[p++] = *s++; o[p] = 0; return p; }
static int appu(char* o, int p, int mx, uint64_t v) { char t[24]; int k = 0; if (!v) t[k++] = '0'; while (v) { t[k++] = (char)('0' + v % 10); v /= 10; } while (k) { if (p < mx - 1) o[p++] = t[--k]; else --k; } o[p] = 0; return p; }

int VMHost::Status(char* out, int mx) {
    int p = 0;
    p = app(out, p, mx, DistroName()); p = app(out, p, mx, " vm: "); p = app(out, p, mx, StateName());
    if (g_err[0] && (g_state == VMH_FAILED || g_state == VMH_OFF)) { p = app(out, p, mx, " ("); p = app(out, p, mx, g_err); p = app(out, p, mx, ")"); }
    p = app(out, p, mx, "\n  uptime s: "); p = appu(out, p, mx, UptimeMs() / 1000);
    p = app(out, p, mx, ", boots: "); p = appu(out, p, mx, g_gen);
    p = app(out, p, mx, ", guest reboots: "); p = appu(out, p, mx, g_reboots);
    p = app(out, p, mx, "\n  agent: "); p = app(out, p, mx, AgentReady() ? "ready" : "not connected");
    p = app(out, p, mx, "\n  guest ram mb: "); p = appu(out, p, mx, g_cur_ram);
    p = app(out, p, mx, ", resident mb: "); p = appu(out, p, mx, (GuestMemoryManager::ResidentBytes() >> 20));
    p = app(out, p, mx, "\n  slices: "); p = appu(out, p, mx, g_slices);
    p = app(out, p, mx, " (idle "); p = appu(out, p, mx, g_idle_slices);
    p = app(out, p, mx, "), host ms in guest: "); p = appu(out, p, mx, g_run_us / 1000);
    const VMStats& st = Hypervisor::GetStats();
    p = app(out, p, mx, "\n  exits: "); p = appu(out, p, mx, st.total_exits);
    p = app(out, p, mx, " io: "); p = appu(out, p, mx, st.io_exits);
    p = app(out, p, mx, " mmio: "); p = appu(out, p, mx, st.mmio_exits);
    p = app(out, p, mx, " irq inj: "); p = appu(out, p, mx, st.irq_injections);
    uint32_t r = 0, w = 0, f = 0, e = 0;
    VBlk::Stats(&r, &w, &f, &e);
    p = app(out, p, mx, "\n  disk: reads "); p = appu(out, p, mx, r);
    p = app(out, p, mx, " ("); p = appu(out, p, mx, VBlk::BytesRead() >> 20);
    p = app(out, p, mx, " MB) writes "); p = appu(out, p, mx, w);
    p = app(out, p, mx, " ("); p = appu(out, p, mx, VBlk::BytesWritten() >> 20);
    p = app(out, p, mx, " MB) flushes "); p = appu(out, p, mx, f);
    p = app(out, p, mx, " errors "); p = appu(out, p, mx, e);
    p = app(out, p, mx, "\n  console: out "); p = appu(out, p, mx, GuestConsole::BytesOut(0));
    p = app(out, p, mx, " in "); p = appu(out, p, mx, GuestConsole::BytesIn(0));
    p = app(out, p, mx, "\n");
    p += VNet::Status(out + p, mx - p);
    p += WLBridge::Status(out + p, mx - p);
    p += VAudio::Status(out + p, mx - p);
    return p;
}

// settings > linux
int VMHost::DistroCount() { return g_distro_count; }
const VMHost::DistroDesc* VMHost::GetDistro(int i) {
    if (i < 0 || i >= g_distro_count) i = 0;
    return &g_distros[i];
}
int VMHost::DistroIndex(const char* id) {
    for (int i = 0; id && i < g_distro_count; i++) {
        const char* a = g_distros[i].id; const char* b = id;
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b) return i;
    }
    return -1;
}
bool VMHost::Enabled() { return UIConfig::Bool("linux.enabled", true); }
static int g_distro_override = -1;   // kurono.vmdistro=, -1 = none
void VMHost::SetDistroOverride(const char* id) { g_distro_override = DistroIndex(id); }
bool VMHost::DistroFromCmdline() { return g_distro_override >= 0 && g_distros[g_distro_override].status == DS_READY; }
void VMHost::SetAutoSwitch(bool on) { g_autoswitch = on; }
void VMHost::SetDistroSticky(bool on) { g_distro_sticky = on; }
void VMHost::SetStopLegacy(bool on) { g_stop_legacy = on; }
void VMHost::SetSwitchTest(int mode) { g_switchtest = mode; }

bool VMHost::SelectDistro(const char* id) {
    int i = DistroIndex(id);
    if (i < 0 || g_distros[i].status != DS_READY) {
        set_err("that distribution is not available");
        return false;
    }
    int was = SelectedDistro();
    UIConfig::Set("linux.distro", g_distros[i].id, true);
    // kurono.vmdistro= names the distro of the first start of a test boot. later starts follow
    // the choice made in settings > linux. kurono.vmdistro.sticky=1 makes the flag win for the
    // whole boot.
    if (g_distro_override >= 0 && !g_distro_sticky) {
        SerialLogger::Log("[vmhost] kurono.vmdistro=");
        SerialLogger::Log(g_distros[g_distro_override].id);
        SerialLogger::Log(" dropped: the choice made in settings decides now\r\n");
        g_distro_override = -1;
    }
    SerialLogger::Log("[vmhost] distro selected: ");
    SerialLogger::Log(g_distros[i].id);
    SerialLogger::Log(" (was ");
    SerialLogger::Log(g_distros[was].id);
    SerialLogger::Log(")\r\n");
    if (!g_autoswitch) return true;
    int st = g_state;
    bool active = st == VMH_RUNNING || st == VMH_STARTING || st == VMH_STOPPING;
    if (active && g_distro == DISTRO_KURONO) return true;       // never touch a kurono guest
    if (active && g_distro != i) {
        SerialLogger::Log("[vmhost] switching ");
        SerialLogger::Log(g_distros[g_distro].id);
        SerialLogger::Log(" -> ");
        SerialLogger::Log(g_distros[i].id);
        SerialLogger::Log(": clean shutdown of the running guest first (30 s, then forced), then the new one starts\r\n");
        g_start_at = 0;
        g_restart = 1;
        if (st != VMH_STOPPING) g_req_stop = 1;
    } else if (!active && (g_start_at || g_req_start || g_restart)) {
        g_req_distro = i;                                        // a queued start takes the new choice
    }
    return true;
}

int VMHost::SelectedDistro() {
    if (g_distro_override >= 0 && g_distros[g_distro_override].status == DS_READY) return g_distro_override;
    const char* cfg = UIConfig::Str("linux.distro", "");
    // no choice in settings yet: the one the setup installed (LXSETUP.CFG)
    if (!cfg || !cfg[0]) {
        int st = -1, rd = LinuxGet::RecordedDistro(&st);
        if (rd >= 0 && rd < g_distro_count && g_distros[rd].status == DS_READY) {
            // a download still on its way is not the default while the other one can run
            int other = rd == DISTRO_ALPINE ? (int)DISTRO_DEBIAN : (int)DISTRO_ALPINE;
            if (st != 1 && DistroInstalled(other) == 0) return other;
            return rd;
        }
        cfg = "alpine";
    }
    int i = DistroIndex(cfg);
    return (i >= 0 && g_distros[i].status == DS_READY) ? i : (int)DISTRO_ALPINE;
}
static int s_inst_why[4] = { -1, -1, -1, -1 };
static uint64_t s_inst_at[4] = { 0, 0, 0, 0 };
void VMHost::ForgetInstalled() { for (int k = 0; k < 4; k++) s_inst_why[k] = -1; }
int VMHost::DistroInstalled(int i) {
    if (i < 0 || i >= g_distro_count) return 1;
    int* s_why = s_inst_why;
    uint64_t* s_at = s_inst_at;
    uint64_t now = Timer::GetRealMs64();
    if (i < 4 && s_why[i] >= 0 && now - s_at[i] < 10000) return s_why[i];
    const DistroDesc* d = &g_distros[i];
    if (i == DISTRO_OWN) {
        int c = OwnLinux::Chosen();
        OwnLinux::Found f;
        return c < 0 ? 1 : (OwnLinux::Get(c, &f) && f.state == OwnLinux::ST_OK ? 0 : 6);   // cached scan, no cache here
    }
    int why = DiskLog::GuestImage(d->image83, nullptr, nullptr);
    if (why == 0 && i == DISTRO_DEBIAN &&
        (!KAsset::Size(d->kernel83, nullptr, nullptr) || !KAsset::Size(d->initrd83, nullptr, nullptr)))
        why = 4;
    if (why == 0 && i == DISTRO_ALPINE && (!alpine_kernel_size() || !alpine_initramfs_size())) why = 4;
    // the setup (or a download) reserved and started this one but did not finish it
    if (why == 0 || why == 4) {
        int st = -1;
        if (LinuxGet::RecordedDistro(&st) == i && st == 0) why = LinuxGet::ImageHoldsFs(d->image83) ? 7 : 5;
    }
    if (why != 0 && why != 2 && why != 4 && why != 5 && why != 7) why = 1;
    if (i < 4) { s_why[i] = why; s_at[i] = now; }
    return why;
}

uint32_t VMHost::ConfiguredRamMb() {
    if (g_ram_cmdline) return g_ram_default;
    int mb = UIConfig::Int("linux.ram_mb", 0);
    if (mb >= 128 && mb <= (int)GUEST_MAX_RAM_MB) return (uint32_t)mb;
    // dynamic mode: the guest sees half of the host's ram (up to the guest cap); host
    // frames are only taken as it touches them
    if (!g_fixed) {
        uint64_t half = PMM::GetTotalMemory() / 2 / (1024 * 1024);
        // more than about 3 gb needs the lazy table (not amd-v, not a passed-through device)
        const uint64_t cap = VMM::GetType() == VIRT_AMD_SVM || PCIPassthrough::ReservedCount() || Hypervisor::HasFlag("kurono.vm.highram=0") ? GUEST_MAX_LOW_MB : GUEST_MAX_RAM_MB;
        if (half > cap) half = cap;
        if (half >= g_ram_default) return (uint32_t)half;
    }
    return g_ram_default;
}
bool VMHost::RamFromCmdline() { return g_ram_cmdline; }

// kurono.vmboot=1 (test rig): start the vm at boot as if linux.autostart were
// set, so a vm + firefox boot needs no saved setting.
static bool g_force_autostart = false;
void VMHost::SetForceAutostart(bool on) { g_force_autostart = on; }

// kurono.vmtest
static void test_entry() {
    for (;;) {
        if (!g_testcmds[0] || !VMHost::AgentReady()) { Scheduler::SleepMs(200); continue; }
        char cmds[sizeof(g_testcmds)];
        for (unsigned i = 0; i < sizeof(cmds); i++) cmds[i] = g_testcmds[i];
        g_testcmds[0] = 0;
        char* p = cmds;
        while (*p) {
            while (*p == ' ') p++;
            char* e = p;
            while (*e && !(e[0] == ';' && e[1] == ';')) e++;
            bool last = !*e;
            *e = 0;
            char* t = e;
            while (t > p && t[-1] == ' ') *--t = 0;
            if (*p == '@' && p[1] == 's') {
                int s = (int)parse_u(p + 7, nullptr);
                SerialLogger::Log("[vmtest] sleep "); SerialLogger::LogDec(s); SerialLogger::Log("\r\n");
                for (int i = 0; i < s * 10; i++) Scheduler::SleepMs(100);
            } else if (*p) {
                static char res[8192]; int rc = -1;
                SerialLogger::Log("[vmtest] $ "); SerialLogger::Log(p); SerialLogger::Log("\r\n");
                int n = VMHost::Exec(p, res, (int)sizeof(res), 300000, &rc);
                VmTrace::diskLine(false);
                if (n < 0) SerialLogger::Log("[vmtest] (timeout)\r\n");
                else {
                    for (int i = 0, ls = 0; i <= n; i++) {
                        if (i == n || res[i] == '\n') {
                            if (i > ls) {
                                char sv = res[i]; res[i] = 0;
                                SerialLogger::Log("[vmtest] > "); SerialLogger::Log(res + ls); SerialLogger::Log("\r\n");
                                if (i < n) res[i] = sv;
                            }
                            ls = i + 1;
                        }
                    }
                    SerialLogger::Log("[vmtest] rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
                }
            }
            if (last) break;
            p = e + 2;
        }
    }
}
// kurono.vmswitchtest=1|2
// the settings > linux flows against the real host: start what is selected, choose the other distro
// while it runs (it must shut down cleanly and the chosen one must come up), restart, switch back,
// shut down, choose while stopped (nothing may start), start. PASS needs every stop clean (no forced
// fallback) and every start to be the distro that was chosen. 2 = power the machine off after.
static void switch_test_entry() {
    static const char* nm[2] = { "alpine", "debian" };
    bool ok = true;
    auto say = [](const char* a, const char* b = "", const char* c = "", const char* d = "", const char* e = "") {
        SerialLogger::Log("[vmswitch] "); SerialLogger::Log(a); SerialLogger::Log(b); SerialLogger::Log(c);
        SerialLogger::Log(d); SerialLogger::Log(e); SerialLogger::Log("\r\n");
    };
    auto fail = [&](const char* a, const char* b = "") { say("FAIL: ", a, b); ok = false; };
    // waits until a running guest of this distro has its guest agent up, or returns false
    // after ms milliseconds.
    auto up = [&](int distro, uint32_t gen_after, uint32_t ms) {
        uint64_t t0 = Timer::GetRealMs64();
        while (Timer::GetRealMs64() - t0 < ms) {
            if (g_state == VMHost::VMH_RUNNING && g_agent_ready && g_distro == distro && g_gen != gen_after) return true;
            if (g_state == VMHost::VMH_FAILED) return false;
            Scheduler::SleepMs(100);
        }
        return false;
    };
    auto off = [&](uint32_t ms) {
        uint64_t t0 = Timer::GetRealMs64();
        while (Timer::GetRealMs64() - t0 < ms) {
            if (g_state == VMHost::VMH_OFF || g_state == VMHost::VMH_FAILED) return true;
            Scheduler::SleepMs(100);
        }
        return false;
    };
    Scheduler::SleepMs(4000);
    int a = VMHost::SelectedDistro();
    int b = a == VMHost::DISTRO_DEBIAN ? VMHost::DISTRO_ALPINE : VMHost::DISTRO_DEBIAN;
    say("1. start ", nm[a], " (boot flag or settings)");
    uint32_t gen = g_gen;
    if (!VMHost::Start(a, 0) || !up(a, gen, 150000)) { fail("first start did not come up as ", nm[a]); goto done; }
    say("   up: ", nm[g_distro]);

    say("2. settings: use ", nm[b], " while ", nm[a]);
    gen = g_gen;
    VMHost::SelectDistro(nm[b]);
    if (VMHost::SelectedDistro() != b) { fail("SelectedDistro did not follow the choice (the boot flag still wins)"); goto done; }
    if (!up(b, gen, 240000)) { fail("the chosen distro never came up: ", nm[b]); goto done; }
    if (g_last_stop_forced) fail("the switch needed the forced stop");
    say("   up: ", nm[g_distro]);

    say("3. restart ", nm[b]);
    gen = g_gen;
    VMHost::Restart();
    if (!up(b, gen, 240000)) { fail("restart did not bring back ", nm[b]); goto done; }
    if (g_last_stop_forced) fail("the restart needed the forced stop");
    say("   up again: ", nm[g_distro]);

    say("4. settings: use ", nm[a], " again");
    gen = g_gen;
    VMHost::SelectDistro(nm[a]);
    if (!up(a, gen, 240000)) { fail("switching back never came up: ", nm[a]); goto done; }
    if (g_last_stop_forced) fail("the switch back needed the forced stop");

    say("5. shut down ", nm[a]);
    VMHost::Stop();
    if (!off(60000)) { fail("shut down did not finish"); goto done; }
    if (g_last_stop_forced) fail("the shut down needed the forced stop");
    say("   off");

    say("6. settings: use ", nm[b], " while stopped (nothing may start)");
    VMHost::SelectDistro(nm[b]);
    Scheduler::SleepMs(3000);
    if (g_state != VMHost::VMH_OFF) { fail("choosing a distro started the vm"); goto done; }
    gen = g_gen;
    if (!VMHost::Start(VMHost::SelectedDistro(), 0) || !up(b, gen, 150000)) { fail("start after the choice was not ", nm[b]); goto done; }
    say("   up: ", nm[g_distro]);
    VMHost::Stop();
    if (!off(60000)) fail("final shut down did not finish");
    if (g_last_stop_forced) fail("the final shut down needed the forced stop");

    say("7. shut down at once after the start, before the agent is up");
    gen = g_gen;
    if (!VMHost::Start(VMHost::SelectedDistro(), 0)) { fail("start for step 7 refused"); goto done; }
    {
        uint64_t t0 = Timer::GetRealMs64();
        while (g_state != VMHost::VMH_RUNNING && Timer::GetRealMs64() - t0 < 20000) Scheduler::SleepMs(5);
    }
    VMHost::Stop();
    if (!off(90000)) { fail("shut down while booting did not finish"); goto done; }
    if (g_last_stop_forced) fail("a stop while booting was forced instead of waiting for the agent");
    say("   off");
done:
    if (g_state != VMHost::VMH_OFF) { VMHost::Kill(); off(10000); }
    SerialLogger::Log(ok ? "[vmswitch] PASS\r\n" : "[vmswitch] FAIL\r\n");
    if (g_switchtest == 2) { Scheduler::SleepMs(500); HAL::PowerOff(); }
    for (;;) Scheduler::SleepMs(1000);
}

// kurono.vmrefusetest=2 forces nothing: one enter, one `vm start`, `vm restart` and `vm stop` on the machine
// as it is (files really missing, table really full). =3 does the same with linux turned off, then turns it
// on again from the window. =1: opens the linux window, forces every reason in turn, presses enter
// in it and compares what the window, `vm start` and settings say with the reason in the log. the last
// two rounds are a stop with nothing running and a start that works.
static void refuse_test_entry() {
    static const char* const nm[FR_COUNT] = { "none", "linux-off", "text-mode", "table-full", "no-answer", "no-vtx", "amd", "under-hypervisor",
        "no-kernel-file", "no-image", "fragmented", "partition-gone", "no-memory", "bad-kernel" };
    static char sh[600], win[220];
    auto say = [](const char* a, const char* b, const char* c = "") { SerialLogger::Log("[vmrefuse] "); SerialLogger::Log(a); SerialLogger::Log(b); SerialLogger::Log(c); SerialLogger::Log("\r\n"); };
    auto has = [](const char* h, const char* n) { for (; n[0] && *h; h++) { int i = 0; while (n[i] && h[i] == n[i]) i++; if (!n[i]) return true; } return false; };
    Scheduler::SleepMs(6000);
    int bad = 0;
    {
        char l[2] = { (char)('0' + VMHost::DistroInstalled(VMHost::DISTRO_ALPINE)), 0 }, m[2] = { (char)('0' + VMHost::DistroInstalled(VMHost::DISTRO_DEBIAN)), 0 };
        say("default distro ", VMHost::GetDistro(VMHost::SelectedDistro())->id);
        say("installed (0 = yes) alpine ", l); say("installed (0 = yes) debian ", m);
    }
    const int mode = (int)Hypervisor::FlagNum("kurono.vmrefusetest", 1);
    if (mode > 1) {
        static const char* const cmds[] = { "vm start", "vm restart", "vm stop", "vm state" };
        if (mode == 3) UIConfig::Set("linux.enabled", "0", true);
        AlpineTerminal::Open();
        for (int r = 0; r < 2; r++) {
            if (mode == 2) { AlpineTerminal::PressEnter(); for (int i = 0; i < 30 && (i < 5 || VMHost::StartPending() || g_state == VMHost::VMH_STARTING); i++) Scheduler::SleepMs(100); }
            Scheduler::SleepMs(400);
            AlpineTerminal::StatusLine(win, sizeof(win)); say("real", " window: ", win);
            VMHost::Info vi; VMHost::GetInfo(&vi); say("real", " settings: ", vi.error ? vi.error : "");
            for (int c = 0; c < 4; c++) {
                sh[0] = 0; KuronoShell::Execute(cmds[c], sh, sizeof(sh));
                for (int i = 0; sh[i]; i++) if (sh[i] == '\n') sh[i] = ' ';
                say(cmds[c], ": ", sh);
            }
        }
        say("RESULT mode done", "");
        if (mode == 3) {
            Scheduler::SleepMs(3000);
            AlpineTerminal::PressEnter();
            bool up = false; for (int i = 0; i < 9000 && !up; i++) { up = VMHost::AgentReady(); Scheduler::SleepMs(100); }
            say("enter while linux is off", up && VMHost::Enabled() ? " turned it on and started, UNDO PASS" : " UNDO FAIL");
        }
        for (;;) Scheduler::SleepMs(1000);
    }
    for (int r = 1; r < FR_COUNT; r++) {
        g_force = r;
        AlpineTerminal::Open();                                   // the first time this is a start too
        Scheduler::SleepMs(300);
        AlpineTerminal::PressEnter();
        for (int i = 0; i < 120 && g_state != VMHost::VMH_FAILED; i++) { VMHost::Info vi; VMHost::GetInfo(&vi); Scheduler::SleepMs(100); }
        Scheduler::SleepMs(400);
        VMHost::Info vi; VMHost::GetInfo(&vi);
        AlpineTerminal::StatusLine(win, sizeof(win));
        say(nm[r], " window: ", win);
        say(nm[r], " settings: ", vi.error ? vi.error : "");
        sh[0] = 0; KuronoShell::Execute("vm start", sh, sizeof(sh));
        for (int i = 0; sh[i]; i++) if (sh[i] == '\n') sh[i] = ' ';
        say(nm[r], " vm start: ", sh);
        for (int i = 0; i < 120 && g_state != VMHost::VMH_FAILED; i++) { VMHost::Info x; VMHost::GetInfo(&x); Scheduler::SleepMs(100); }
        const bool ok = vi.state == VMHost::VMH_FAILED && vi.error && vi.error[0] && (r == FR_LINUX_OFF || has(win, vi.error));
        if (!ok) bad++;
        say(nm[r], ok ? " ok" : " FAIL");
    }
    g_force = FR_NONE;
    VMHost::Stop();
    Scheduler::SleepMs(500);
    AlpineTerminal::StatusLine(win, sizeof(win));
    say("after stop", " window: ", win);
    if (g_state != VMHost::VMH_OFF) bad++;
    AlpineTerminal::PressEnter();
    bool up = false;
    for (int i = 0; i < 9000 && !up; i++) { up = VMHost::AgentReady(); Scheduler::SleepMs(100); }
    say("enter after stop", up ? " started ok" : " FAIL: ", up ? "" : g_err);
    say(bad || !up ? "RESULT FAIL" : "RESULT PASS", "");
    for (;;) Scheduler::SleepMs(1000);
}

void VMHost::SetTestCmds(const char* c) {
    int i = 0;
    while (c && c[i] && i < (int)sizeof(g_testcmds) - 1) { g_testcmds[i] = c[i]; i++; }
    g_testcmds[i] = 0;
}

void VMHost::AutostartAtBoot() {
    // a safe start (Recovery's Safe mode, kurono.safe=1) leaves the linux vm off.
    {
        const char* c = Kos::Cmdline();
        for (const char* q = c; q && *q; q++) {
            if ((q == c || q[-1] == ' ') && q[0] == 'k') {
                const char* t = "kurono.safe=1"; int k = 0;
                while (t[k] && q[k] == t[k]) k++;
                if (!t[k] && (q[k] == ' ' || !q[k])) { SerialLogger::Log("[vmhost] safe start: linux autostart skipped\r\n"); return; }
            }
        }
    }
    if (Enabled()) OwnLinux::StartWorker();   // my linux: its disk scan, in the background
    if (Hypervisor::FlagNum("kurono.vmrefusetest", 0)) { Scheduler::SpawnKernelProcess("vmrefuse", refuse_test_entry, PRIO_NORMAL, 64, 256); return; }
    if (g_switchtest) { Init(); return; }   // kurono.vmswitchtest runs its own start
    if (!Enabled() || (!g_force_autostart && !UIConfig::Bool("linux.autostart", false))) return;
    // called while the desktop is set up, before the scheduler starts: the
    // host process is spawned now and runs once it does
    Init();
    // a few seconds later, so the desktop's first frames and autorun apps
    // are not competing with the 1 s vm creation on the bsp
    SerialLogger::Log("[vmhost] autostart queued\r\n");
    g_req_distro = SelectedDistro();
    g_req_ram = 0;
    g_start_at = Timer::GetRealMs64() + 4000;
}

void VMHost::Restart() {
    if (!Enabled()) { refuse("Linux is turned off in Settings > Linux"); return; }
    if (g_state == VMH_RUNNING || g_state == VMH_STARTING) { g_restart = 1; g_req_stop = 1; return; }
    if (g_state == VMH_STOPPING) { g_restart = 1; return; }
    Start(SelectedDistro(), 0);   // "use debian" applies on the next start
}

void VMHost::GetInfo(Info* o) {
    check_stuck();
    o->state = g_state;
    o->distro = g_distro;
    o->uptime_ms = UptimeMs();
    o->ram_mb = g_cur_ram;
    o->boots = g_gen;
    o->reboots = g_reboots;
    o->agent = AgentReady();
    o->loop_stopped = g_loop_stopped && g_state == VMH_FAILED;
    o->start_pending = g_start_at != 0 || g_restart != 0 || g_req_start != 0;
    o->error = g_err;
}

// end of file.
