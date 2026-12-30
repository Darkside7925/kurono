// the linux vm settings page: distribution, memory, start at login or on demand, live
// status, the disk image and the guest's apps. everything is saved in ui.conf under linux.*.
#include "system_settings.h"
#include "../system/gfx_pack.h"      // Mesa for linux programs
#include "../linux/kls.h"
#include "../linux/linux_kernel.h"
#include "settings_linux.h"
#include "alpine_term.h"
#include "../virt/vm_host.h"
#include "../virt/vmm.h"
#include "../virt/hypervisor.h"
#include "../virt/guest_mem.h"
#include "../drivers/disklog.h"
#include "../drivers/timer.h"
#include "../drivers/cpu_detect.h"   // processor count
#include "../drivers/graphics.h"
#include "../proc/scheduler.h"
#include "../system/ui_config.h"
#include "../kernel/pmm.h"
#include "../drivers/serial.h"
#include "../proc/spinlock.h"
#include "../system/linux_get.h"       // download and build a distribution here
#include "../virt/ownlinux.h"          // my linux: the installed linux as a guest
#include "../system/grub_entry.h"      // add Kurono to the installed linux's GRUB

using namespace SettingsUI;

// page state
static bool s_on = true;
static int  s_auto = 0;            // 0 when needed, 1 at login
static int  s_ram = 1024;
static int  s_limit = 0;         // 0 = as much as needed, 1 = the two sliders
static int  s_cpus = 4, s_cpus_hi = 4;
static int  s_ram_lo = 256, s_ram_hi = 2048;
static uint64_t s_img_bytes = 0;
static int  s_img_why = 1;         // DiskLog::GuestImage result
static bool s_img_part = false;    // the guest is its own KURONO-LINUX partition
static bool same_id(const char* a, const char* b){ if(!a || !b) return false; while(*a && *a == *b){ a++; b++; } return *a == *b; }
static bool s_own_write = false;   // linux.own.write as the page shows it
static bool s_own_confirm = false; // the write-through toggle waits for "Turn on"
static char s_own_msg[160] = "";

static void size_str(uint64_t bytes, char* b, int mx);
// "Arch Linux on nvme0n1p2, kernel 6.18.1"
static void own_sub(const OwnLinux::Found& f, char* sub, int cap){
    char n[16]; IntToStr(f.partno, n, 16);
    StrCpy(sub, "nvme0n1p", cap); StrApp(sub, n, cap);
    if(f.kver[0]){ StrApp(sub, ", kernel ", cap); StrApp(sub, f.kver, cap); }
}
// the distribution row of my linux, and the other installs to pick from
static void own_rows(int sel, bool active, const VMHost::Info& vi){
    char title[96], sub[200];
    if(!OwnLinux::Enabled()){ Info("My Linux", "Off", "Turned off with the boot option kurono.ownlinux=0"); return; }
    int n = OwnLinux::Count(), c = OwnLinux::Chosen();
    OwnLinux::Found f;
    if(n <= 0 || c < 0 || !OwnLinux::Get(c, &f)){
        Info("My Linux", "None found", "No installed Linux on the disk that holds Kurono (ext4 systems are found)");
        return;
    }
    StrCpy(title, f.name[0] ? "My Linux: " : "My Linux", 96); StrApp(title, f.name, 96);
    own_sub(f, sub, 200);
    if(f.state != OwnLinux::ST_OK){
        StrApp(sub, ". ", 200); StrApp(sub, f.why, 200);
        Info(title, "Can't start", sub, T().warn);
    } else if(sel == VMHost::DISTRO_OWN){
        if(active && vi.distro != VMHost::DISTRO_OWN) Info(title, "Switching", "Shutting down the running Linux, then starting this one", T().warn);
        else Info(title, active ? "In use" : "Selected", active ? sub : "Used from the next start", T().success);
    } else if(Button(title, "Use", BTN_SECONDARY, sub)){
        VMHost::SelectDistro("mylinux");
        Graphics::MarkUIDirty();
    }
    for(int k = 0; k < n && k < 8; k++){
        OwnLinux::Found o;
        if(k == c || !OwnLinux::Get(k, &o)) continue;
        PushId(40 + k);
        StrCpy(title, "Also on this disk: ", 96); StrApp(title, o.name, 96);
        own_sub(o, sub, 200);
        if(o.state != OwnLinux::ST_OK){ StrApp(sub, ". ", 200); StrApp(sub, o.why, 200); Info(title, "Can't start", sub, T().warn); }
        else if(Button(title, "Pick", BTN_SECONDARY, sub)){ OwnLinux::ChoosePart(o.partuuid); Graphics::MarkUIDirty(); }
        PopId();
    }
}
// the my linux group: how its disk is used, kurono's changes
static void own_group(bool active){
    char buf[96], sub[200];
    int c = OwnLinux::Chosen();
    OwnLinux::Found f;
    if(c < 0 || !OwnLinux::Get(c, &f)) return;
    Group("My Linux");
    s_own_write = UIConfig::Bool("linux.own.write", false);
    if(OwnLinux::WriteTestFlag())
        Info("Boot option kurono.ownlinux.writetest", "Write-through", "This boot writes to the installed system, whatever the setting below", T().warn);
    bool want = s_own_write || s_own_confirm;
    if(Toggle("Write to the installed system", &want,
              want ? "On: changes go directly to the installed system partition" : "Off: changes are kept apart, on the KURONO partition")){
        if(want && !s_own_write) s_own_confirm = true;
        else if(!want){ s_own_confirm = false; UIConfig::Set("linux.own.write", "0", true); UIConfig::Save(); }
        Graphics::MarkUIDirty();
    }
    if(s_own_confirm && !s_own_write){
        Info("Are you sure?", "Risky", "Kurono will write directly to that partition. Shut it down cleanly in Kurono every time, or it may need a disk check. Changes Kurono keeps in its own overlay are not written to the installed system in this mode", T().danger);
        if(Button("Write to the installed system", "Turn on", BTN_DESTRUCTIVE, "Used from the next start")){
            UIConfig::Set("linux.own.write", "1", true); UIConfig::Save();
            s_own_confirm = false; Graphics::MarkUIDirty();
        }
        if(Button("Keep it read only", "Cancel", BTN_SECONDARY, nullptr)){ s_own_confirm = false; Graphics::MarkUIDirty(); }
    }
    if(f.hibernated){
        Info("Saved session", "Hibernated",
             "A saved session is in its swap. Throwing it away loses that saved session; the system then starts as it is on disk now", T().warn);
        if(Button("Throw the hibernated session away and start", "Start", BTN_PRIMARY,
                  "Loses the saved session and starts the installed system as it is on disk")){
            OwnLinux::StartWith(OwnLinux::CONF_HIBERNATE);
            Graphics::MarkUIDirty();
        }
    }
    if(f.dirty && OwnLinux::WriteThrough()){
        Info("Not shut down cleanly", "Repair needed",
             "Your Linux was not shut down cleanly. Repair it and start? Its own disk check does it, as after a power cut, and the installed system is changed by it", T().warn);
        if(Button("Your Linux was not shut down cleanly. Repair it and start?", "Repair and start", BTN_PRIMARY,
                  "Checks and repairs its disk, then starts it")){
            OwnLinux::StartWith(OwnLinux::CONF_REPAIR);
            Graphics::MarkUIDirty();
        }
    }
    if(f.dirty && !OwnLinux::WriteThrough()){
        Info("Not shut down cleanly", "Repaired at the start",
             "Its disk is repaired in the copy Kurono keeps; the installed system itself is unchanged. Discard Kurono's changes takes it back");
    }
    if(f.stale_overlay){
        Info("Kurono's old changes", "No longer fit",
             "Its superblock changed since Kurono made its changes, so the old changes no longer fit it. Start with the present state keeps the old overlay aside until you delete it", T().warn);
        if(Button("Start with the present state", "Start", BTN_PRIMARY,
                  "Keeps the old overlay aside and starts the installed system as it is now")){
            OwnLinux::StartWith(OwnLinux::CONF_FRESH);
            Graphics::MarkUIDirty();
        }
    }
    if(f.has_efi){
        if(OwnLinux::EfiInUse()){
            Info("EFI files", "Kept inside Kurono",
                 "Its boot files are kept inside Kurono; the real EFI partition is not written");
        } else if(f.efi_why[0]){
            Info("EFI files", "Not found", f.efi_why, T().warn);
        }
    }
    if(OwnLinux::HasOldOverlay()){
        Info("Kurono's old changes", "Kept aside", "An old overlay from a changed superblock is kept aside until you delete it");
        if(Button("Delete the old overlay", "Delete", BTN_DESTRUCTIVE, "The old changes kept aside are removed")){
            char om[160]; OwnLinux::DeleteOldOverlay(om, sizeof(om));
            Graphics::MarkUIDirty();
        }
    }
    uint64_t ob = 0; uint32_t oc = 0;
    bool have = OwnLinux::OverlayInfo(&ob, &oc);
    if(have){ size_str(ob, buf, 96); StrCpy(sub, "Kept on the KURONO partition; the installed system is unchanged", 200); }
    else { StrCpy(buf, "None yet", 96); StrCpy(sub, "Made on the first start", 200); }
    Info("Kurono's changes", buf, sub);
    if(have && !active){
        if(Button("Discard Kurono's changes", "Discard", BTN_DESTRUCTIVE, "The next start sees the installed system exactly as it is")){
            OwnLinux::DiscardOverlay(s_own_msg, sizeof(s_own_msg));
            Graphics::MarkUIDirty();
        }
    }
    {   // the request's answer, then the host thread's
        const char* dm = OwnLinux::DiscardMsg();
        const char* am = OwnLinux::ActionMsg();
        if(am && am[0]) Note(am); else if(dm && dm[0]) Note(dm); else if(s_own_msg[0]) Note(s_own_msg);
    }
    const char* note = OwnLinux::Note();
    if(note && note[0]) Info("Last start", "Note", note, T().warn);
    if(!active && Button("Installed systems", "Look again", BTN_SECONDARY, "Reads the disk again for installed Linux systems")){
        OwnLinux::RequestRescan();
        Graphics::MarkUIDirty();
    }
    EndGroup();
}

// guest answers, filled by the worker
static const int MAX_APPS = 16;
struct GuestApp { char id[40]; char name[32]; char exec[48]; };
static GuestApp s_apps[MAX_APPS];
static volatile int s_app_count = 0;
static bool s_app_dock[MAX_APPS];
static volatile uint64_t s_df_total_kb = 0, s_df_used_kb = 0;
static volatile int  s_q_state = 0;          // 0 none, 1 asked, 2 running, 3 done, 4 failed
static uint32_t s_q_gen = 0;                 // vm generation the answers belong to
static uint32_t s_q_ms = 0;                  // when they were asked for
static volatile int s_launch = -1;           // dock slot waiting for the agent
static Process* s_worker = nullptr;
static volatile int s_worker_spawning = 0;   // LaunchTerminal may come from a shell process too

// new linux terminals waiting for the agent: a small ring of optional commands
static const int TERMQ_N = 8;
static const int TERMQ_CMD = 200;
static char s_termq[TERMQ_N][TERMQ_CMD];
static int s_termq_head = 0, s_termq_tail = 0;
static Spinlock s_termq_lock;
static uint32_t s_foot_gen = 0;              // vm generation foot was found (or installed) in

// dock slots: linux.dock0..7 = "Name|exec" (empty = free)
static const int DOCK_SLOTS = 8;
static char s_dock_name[DOCK_SLOTS][32];
static char s_dock_exec[DOCK_SLOTS][48];
static bool s_dock_loaded = false;

static bool s_eq(const char* a, const char* b){
    if(!a || !b) return false;
    while(*a && *a == *b){ a++; b++; }
    return *a == 0 && *b == 0;
}
static void slot_key(int i, char* k){ StrCpy(k, "linux.dock", 16); char d[2] = { (char)('0' + i), 0 }; StrApp(k, d, 16); }

static void dock_load(){
    for(int i = 0; i < DOCK_SLOTS; i++){
        char k[16]; slot_key(i, k);
        const char* v = UIConfig::Str(k, "");
        int a = 0, b = 0, p = 0;
        while(v[p] && v[p] != '|' && a < 31) s_dock_name[i][a++] = v[p++];
        s_dock_name[i][a] = 0;
        while(v[p] && v[p] != '|') p++;
        if(v[p] == '|') p++;
        while(v[p] && b < 47) s_dock_exec[i][b++] = v[p++];
        s_dock_exec[i][b] = 0;
        if(!s_dock_exec[i][0]) s_dock_name[i][0] = 0;
    }
    s_dock_loaded = true;
}
static int dock_find(const char* exec){
    for(int i = 0; i < DOCK_SLOTS; i++) if(s_dock_exec[i][0] && s_eq(s_dock_exec[i], exec)) return i;
    return -1;
}
static void dock_set(const GuestApp& a, bool on){
    if(!s_dock_loaded) dock_load();
    int i = dock_find(a.exec);
    char k[16];
    if(on){
        if(i >= 0) return;
        for(i = 0; i < DOCK_SLOTS && s_dock_exec[i][0]; i++) {}
        if(i >= DOCK_SLOTS) return;           // full
        char v[48]; StrCpy(v, a.name, 48); StrApp(v, "|", 48); StrApp(v, a.exec, 48);
        slot_key(i, k); UIConfig::Set(k, v, true);
    } else {
        if(i < 0) return;
        slot_key(i, k); UIConfig::Set(k, "", true);
    }
    UIConfig::Save();
    dock_load();
    Graphics::MarkUIDirty();                  // the dock changes
}

// the worker that asks the guest agent questions and runs the dock launches.
static const char* kAppsCmd =
    "for f in /usr/share/applications/*.desktop; do [ -f \"$f\" ] || continue; "
    "grep -q '^NoDisplay=true' \"$f\" && continue; grep -q '^Terminal=true' \"$f\" && continue; "
    "n=$(grep -m1 '^Name=' \"$f\" | cut -d= -f2-); e=$(grep -m1 '^Exec=' \"$f\" | cut -d= -f2- | sed 's/ *%.*//'); "
    "[ -n \"$e\" ] && echo \"$(basename \"$f\" .desktop)|$n|$e\"; done";

static uint64_t parse_u64(const char*& p){
    while(*p == ' ' || *p == '\t') p++;
    uint64_t v = 0;
    while(*p >= '0' && *p <= '9') v = v * 10 + (uint64_t)(*p++ - '0');
    return v;
}

static void parse_apps(const char* out){
    int n = 0;
    const char* p = out;
    while(*p && n < MAX_APPS){
        const char* e = p; while(*e && *e != '\n') e++;
        GuestApp& a = s_apps[n];
        int f = 0, k = 0; a.id[0] = a.name[0] = a.exec[0] = 0;
        for(const char* q = p; q < e; q++){
            if(*q == '|' && f < 2){ f++; k = 0; continue; }
            char* dst = f == 0 ? a.id : (f == 1 ? a.name : a.exec);
            int cap = f == 0 ? 40 : (f == 1 ? 32 : 48);
            if(k < cap - 1){ dst[k++] = *q; dst[k] = 0; }
        }
        if(f == 2 && a.exec[0]){ if(!a.name[0]) StrCpy(a.name, a.id, 32); n++; }
        p = *e ? e + 1 : e;
    }
    s_app_count = n;
}

// wait for a starting vm's agent. VMHost::WaitAgent gives up at once while the host has not taken
// the start request yet (state still off), so allow that for a few seconds first.
static bool wait_agent(uint32_t timeout_ms){
    uint32_t t0 = Timer::GetRealMs();
    for(;;){
        if(VMHost::AgentReady()) return true;
        VMHost::State st = VMHost::GetState();
        uint32_t el = Timer::GetRealMs() - t0;
        if(st == VMHost::VMH_FAILED && el > 3000) return false;
        if(st == VMHost::VMH_OFF && el > 8000) return false;
        if(el > timeout_ms) return false;
        Scheduler::SleepMs(100);
    }
}

// foot in the guest: present in the debian image, apk/apt installs it once when missing
static const char* kFootCheck = "command -v foot >/dev/null 2>&1";
// retried for about a minute: right after the guest boots its network is often not up yet
static const char* kFootInstall =
    "i=0; while [ $i -lt 20 ]; do "
    "if command -v apk >/dev/null 2>&1; then apk add --no-cache -q foot && "
    "{ ls /usr/share/fonts/*/* >/dev/null 2>&1 || apk add --no-cache -q font-dejavu; }; "
    "else export DEBIAN_FRONTEND=noninteractive; apt-get install -y -q foot || "
    "{ apt-get update -q && apt-get install -y -q foot; }; fi; "
    "command -v foot >/dev/null 2>&1 && break; i=$((i+1)); sleep 3; done; command -v foot >/dev/null 2>&1";

static bool termq_pop(char* cmd){
    SpinLockGuard g(s_termq_lock);
    if(s_termq_tail == s_termq_head) return false;
    StrCpy(cmd, s_termq[s_termq_tail], TERMQ_CMD);
    s_termq_tail = (s_termq_tail + 1) % TERMQ_N;
    return true;
}

static void launch_terminal_now(const char* cmd, char* out, int outmax){
    if(!wait_agent(180000)){ SerialLogger::Log("[linux] terminal dropped (no guest agent)\r\n"); return; }
    uint32_t gen = VMHost::Generation();
    if(s_foot_gen != gen){
        int rc = -1;
        VMHost::Exec(kFootCheck, out, outmax, 15000, &rc);
        if(rc != 0){
            SerialLogger::Log("[linux] foot is not in the guest, installing it\r\n");
            VMHost::Exec(kFootInstall, out, outmax, 600000, &rc);
            SerialLogger::Log("[linux] foot install rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
            if(rc != 0){ SerialLogger::Log("[linux] terminal dropped (no foot)\r\n"); return; }
        }
        s_foot_gen = gen;
    }
    // the agent runs the line as `sh -lc "exec <line>"` in its own session: a login shell on
    // foot's pty, or the command first and then a login shell. single quotes in cmd are escaped.
    char line[TERMQ_CMD * 4 + 96];
    int p = 0;
    const char* pre = (cmd && cmd[0]) ? "run foot -D /root -- sh -lc '" : "run foot -L -D /root";
    while(*pre && p < (int)sizeof(line) - 1) line[p++] = *pre++;
    if(cmd && cmd[0]){
        for(int i = 0; cmd[i] && p < (int)sizeof(line) - 40; i++){
            if(cmd[i] == '\''){ const char* q = "'\\''"; while(*q) line[p++] = *q++; }
            else line[p++] = cmd[i];
        }
        // then the account's own shell as a login shell (bash on debian, ash on alpine)
        const char* post = "; s=$(getent passwd $(id -u) | cut -d: -f7); exec \"${s:-/bin/sh}\" -l'";
        while(*post && p < (int)sizeof(line) - 1) line[p++] = *post++;
    }
    line[p] = 0;
    VMHost::AgentSend(line);
    SerialLogger::Log("[linux] new terminal: "); SerialLogger::Log(line); SerialLogger::Log("\r\n");
}

static void worker_entry(){
    static char out[8192];
    for(;;){
        {
            char tcmd[TERMQ_CMD];
            while(termq_pop(tcmd)) launch_terminal_now(tcmd, out, (int)sizeof(out));
        }
        if(s_launch >= 0){
            int i = s_launch;
            bool up = VMHost::WaitAgent(120000);
            if(up && i < DOCK_SLOTS && s_dock_exec[i][0]){
                char line[64]; StrCpy(line, "run ", 64); StrApp(line, s_dock_exec[i], 64);
                VMHost::AgentSend(line);
                SerialLogger::Log("[linux] dock launch: "); SerialLogger::Log(line); SerialLogger::Log("\r\n");
            } else SerialLogger::Log("[linux] dock launch dropped (no guest agent)\r\n");
            s_launch = -1;
        }
        if(s_q_state == 1){
            if(!VMHost::AgentReady()){ s_q_state = 4; continue; }
            s_q_state = 2;
            uint32_t gen = VMHost::Generation();
            int rc = -1;
            int n = VMHost::Exec("df -kP / | tail -n 1", out, (int)sizeof(out), 15000, &rc);
            if(n > 0){
                // "dev 1k-blocks used available capacity mount"
                const char* p = out;
                while(*p && *p != ' ' && *p != '\t') p++;
                uint64_t total = parse_u64(p), used = parse_u64(p);
                if(total){ s_df_total_kb = total; s_df_used_kb = used; }
            }
            n = VMHost::Exec(kAppsCmd, out, (int)sizeof(out), 20000, &rc);
            if(n >= 0) parse_apps(out);
            s_q_gen = gen;
            s_q_state = n >= 0 ? 3 : 4;
            Graphics::MarkUIDirty();
        }
        Scheduler::SleepMs(200);
    }
}

static void ensure_worker(){
    if(s_worker || !Scheduler::IsPreemptiveKernelSchedulerActive()) return;
    if(__atomic_exchange_n(&s_worker_spawning, 1, __ATOMIC_ACQ_REL)) return;   // one spawner
    if(!s_worker) s_worker = Scheduler::SpawnKernelProcess("linuxq", worker_entry, PRIO_NORMAL, 64, 128);
    __atomic_store_n(&s_worker_spawning, 0, __ATOMIC_RELEASE);
}

static void ask_guest(){
    if(s_q_state == 1 || s_q_state == 2) return;
    ensure_worker();
    if(s_worker){ s_q_state = 1; s_q_ms = Timer::GetRealMs(); }
}

// helpers
static void size_str(uint64_t bytes, char* b, int mx){
    uint64_t mb = bytes >> 20, gb = mb / 1024;
    if(gb >= 1){
        IntToStr((int)gb, b, mx); StrApp(b, ".", mx);
        char f[4]; IntToStr((int)((mb % 1024) * 10 / 1024), f, 4); StrApp(b, f, mx);
        StrApp(b, " GB", mx); return;
    }
    IntToStr((int)mb, b, mx); StrApp(b, " MB", mx);
}
static void ram_str(int mb, char* b, int mx){
    if(mb >= 1024 && mb % 1024 == 0){ IntToStr(mb / 1024, b, mx); StrApp(b, " GB", mx); return; }
    if(mb >= 1024){ size_str((uint64_t)mb << 20, b, mx); return; }
    IntToStr(mb, b, mx); StrApp(b, " MB", mx);
}
static void uptime_str(uint32_t ms, char* b, int mx){
    uint32_t s = ms / 1000, m = s / 60, h = m / 60;
    char t[12];
    b[0] = 0;
    if(h){ IntToStr((int)h, t, 12); StrApp(b, t, mx); StrApp(b, " h ", mx); IntToStr((int)(m % 60), t, 12); StrApp(b, t, mx); StrApp(b, " min", mx); }
    else if(m){ IntToStr((int)m, t, 12); StrApp(b, t, mx); StrApp(b, " min", mx); }
    else { IntToStr((int)s, t, 12); StrApp(b, t, mx); StrApp(b, " s", mx); }
}
static bool vtx(){ return Hypervisor::IsAvailable() || VMM::IsSupported(); }

static void linux_on_show(){
    s_on = VMHost::Enabled();
    s_auto = UIConfig::Bool("linux.autostart", false) ? 1 : 0;
    // guest ram: 256 MB up to half the installed ram, below the hypervisor's cap
    uint64_t total_mb = PMM::GetTotalMemory() >> 20;
    int hi = (int)(total_mb / 2);
    if(hi > (int)GUEST_MAX_RAM_MB) hi = (int)GUEST_MAX_RAM_MB;
    hi = (hi / 128) * 128;
    if(hi < 512) hi = 512;
    s_ram_lo = 256; s_ram_hi = hi;
    s_ram = (int)VMHost::ConfiguredRamMb();
    s_cpus_hi = CPUDetect::GetCoreCount();
    if(s_cpus_hi < 1) s_cpus_hi = 1;
    if(s_cpus_hi > 32) s_cpus_hi = 32;
    s_cpus = UIConfig::Int("linux.cpus", 0);
    s_limit = (s_cpus > 0 || UIConfig::Int("linux.ram_mb", 0) > 0) ? 1 : 0;
    if(s_cpus < 1 || s_cpus > s_cpus_hi) s_cpus = s_cpus_hi;
    if(s_ram < s_ram_lo) s_ram = s_ram_lo;
    if(s_ram > s_ram_hi) s_ram = s_ram_hi;
    const VMHost::DistroDesc* d = VMHost::GetDistro(VMHost::SelectedDistro());
    s_img_bytes = 0;
    s_img_why = DiskLog::GuestImage(d->image83, nullptr, &s_img_bytes);
    s_img_part = DiskLog::GuestIsPartition(d->image83);
    if(!s_dock_loaded) dock_load();
    if(VMHost::AgentReady()) ask_guest();
}

static void save_int(const char* k, int v){ UIConfig::SetInt(k, v, true); UIConfig::Save(); }

// linux programs that run in Kurono itself, without the machine below (the linux abi, linux/kls.h)
static void programs_group(){
    static bool on = true; static uint32_t on_ms = 0;
    char buf[96];
    if(!on_ms || Timer::GetRealMs() - on_ms > 1500u) on = KLS::GetState() != KLS_STOPPED;
    Group("Programs in Kurono", "Firefox, git and other Linux programs run directly. They do not need the system below.");
    if(Toggle("Run Linux programs", &on)){
        on_ms = Timer::GetRealMs() | 1u;
        UIConfig::SetInt("system.linux_enabled", on ? 1 : 0, true); UIConfig::Save();
        if(on){ if(KLS::GetState() == KLS_STOPPED) KLS::Start(); }
        else if(KLS::GetState() == KLS_RUNNING) KLS::Stop();
    }
    if(KLS::GetState() == KLS_ERROR) Info("State", "It did not start", nullptr, T().danger);
    if(on){ IntToStr(KLS::LinuxProcessCount(), buf, 96); Info("Running now", buf); Info("Behaves like Linux", LinuxKernel::GetVersion()); }

    // the optional graphics pack (system/gfx_pack.cpp): Mesa for Linux programs.
    GfxPack::Info gi = GfxPack::State();
    char sz[24]; size_str(gi.size_bytes, sz, (int)sizeof(sz));
    if(gi.phase == GfxPack::DOWNLOADING){
        if(Drawing()) Graphics::RequestFrameAt(Timer::GetRealMs() + 250);
        char line[96]; StrCpy(line, gi.label[0] ? gi.label : "Downloading", 96);
        if(line[0] >= 'a' && line[0] <= 'z') line[0] = (char)(line[0] - 32);
        Meter("3D graphics", line, gi.pct, gi.why[0] ? gi.why : nullptr);
        if(Button("What is here stays, it goes on from there", "Stop")) GfxPack::Cancel();
    } else if(gi.phase == GfxPack::FAILED){
        if(Button("3D graphics", "Try again", BTN_PRIMARY, gi.why[0] ? gi.why : "It did not finish")) GfxPack::Start();
    } else if(gi.phase == GfxPack::INSTALLED){
        StrCpy(buf, gi.version[0] ? gi.version : "Installed", 96); StrApp(buf, ", ", 96); StrApp(buf, sz, 96);
        if(Button("3D graphics", "Remove", BTN_DESTRUCTIVE, buf)) GfxPack::Remove();
        if(GfxPack::KindName()[0]) Info("Graphics driver", GfxPack::KindName());
    } else if(gi.phase == GfxPack::NOT_INSTALLED){
        StrCpy(buf, "Mesa from Alpine, signed, ", 96); StrApp(buf, sz, 96);
        if(Button("3D graphics", "Install", BTN_PRIMARY, buf)) GfxPack::Start();
    }
    EndGroup();
}

static void linux_build(){
    char buf[96], sub[128];
    VMHost::Info vi; VMHost::GetInfo(&vi);
    bool running = vi.state == VMHost::VMH_RUNNING;
    bool busy = vi.state == VMHost::VMH_STARTING || vi.state == VMHost::VMH_STOPPING || vi.start_pending;

    // the page shows live state: keep it redrawing while it is open
    if(Drawing()) Graphics::RequestFrameAt(Timer::GetRealMs() + (busy ? 250 : 1000));
    // answers from the guest once its agent is up (and again after every boot)
    // and every 30 s while the page is open, so apps installed meanwhile show up
    if(running && vi.agent && s_q_state != 1 && s_q_state != 2 &&
       (s_q_gen != VMHost::Generation() || Timer::GetRealMs() - s_q_ms > 30000)) ask_guest();

    programs_group();

    Group("A whole Linux", "Alpine, Debian or the Linux installed on this PC, in a machine of its own next to Kurono.");
    if(Toggle("Use a Linux system", &s_on)){
        save_int("linux.enabled", s_on ? 1 : 0);
        if(!s_on && vi.state != VMHost::VMH_OFF && vi.state != VMHost::VMH_FAILED) VMHost::Stop();
        Graphics::MarkUIDirty();
    }
    if(!vtx()) Info("Virtualization", "Not available", "This processor has no Intel VT-x, so Linux cannot run", T().warn);
    else if(!VMM::GuestsAllowed()) Info("Virtualization", "Not on AMD yet", "Kurono cannot run Linux on AMD processors yet", T().warn);
    EndGroup();
    if(!s_on){
        return;
    }

    Group("Which one");
    {
        int sel = VMHost::SelectedDistro();
        for(int i = 0; i < VMHost::DistroCount(); i++){
            const VMHost::DistroDesc* d = VMHost::GetDistro(i);
            PushId(i);
            // a distro only counts as installed when its disk image (and, for
            // debian, its kernel files) are on the KURONO partition; "In use"
            // is the running one, "Selected" the one the next start uses.
            int inst = VMHost::DistroInstalled(i);
            bool active = vi.state != VMHost::VMH_OFF && vi.state != VMHost::VMH_FAILED;
            if(i == VMHost::DISTRO_OWN){
                own_rows(sel, active, vi);
            } else if(d->status != VMHost::DS_READY){
                StrCpy(sub, d->version, 128); StrApp(sub, ". ", 128); StrApp(sub, d->note, 128);
                Info(d->name, "Coming soon", sub);
            } else if(inst != 0){
                if(inst == 5) StrCpy(sub, "The setup did not finish its download", 128);
                else if(inst == 7) StrCpy(sub, "Its setup is not marked as finished, but its disk is not empty", 128);
                else {
                    const char* pd = DiskLog::GuestPartition(nullptr, 0, nullptr);
                    if(inst == 1 && pd && same_id(pd, d->id)) StrCpy(sub, "Its Linux partition (KURONO-LINUX) was not found", 128);
                    else {
                        StrCpy(sub, inst == 4 ? "Its kernel files are missing" : (inst == 2 ? "Its disk image is in pieces on KURONO" : "Not on this PC yet"), 128);
                    }
                }
                // fetch it from the official mirrors and build it here (system/linux_get.cpp)
                // a missing image: Download. an image whose kernel files are gone: Rebuild,
                // which formats the disk image (its contents are lost)
                if(LinuxGet::Enabled() && inst != 2 && !LinuxGet::Busy()){
                    bool rebuild = inst == 4 || inst == 7;
                    StrApp(sub, inst == 7 ? ". Rebuild erases it" : rebuild ? ". Rebuild erases its disk" : "", 128);
                    if(Button(d->name, rebuild ? "Rebuild" : "Download", rebuild ? BTN_DESTRUCTIVE : BTN_PRIMARY, sub)){
                        char why[160];
                        uint32_t fl = LinuxGet::F_GUEST | LinuxGet::F_FIRMWARE | (rebuild ? (uint32_t)LinuxGet::F_REBUILD : 0u);
                        if(!LinuxGet::Start(i, fl, why, sizeof(why)))
                            SerialLogger::Log("[settings] linux download refused\r\n");
                        Graphics::MarkUIDirty();
                    }
                } else Info(d->name, "Not installed", sub, T().warn);
            } else if(i == sel){
                if(active && vi.distro != i)
                    Info(d->name, "Switching", "Shutting down the running Linux, then starting this one", T().warn);
                else
                    Info(d->name, active ? "In use" : "Selected", active ? d->version : "Used from the next start", T().success);
            } else if(Button(d->name, "Use", BTN_SECONDARY, active && vi.distro == i ? "Running now" : d->version)){
                // saves the choice and, when another guest is up, shuts it down cleanly and starts this one
                VMHost::SelectDistro(d->id);
                linux_on_show();
            }
            PopId();
        }
    }
    if(VMHost::DistroFromCmdline())
        Info("Boot option kurono.vmdistro", VMHost::GetDistro(VMHost::SelectedDistro())->name, "Picks the distribution until you choose one here", T().warn);
    EndGroup();

    // the download job, while it runs and after it ended this boot
    {
        LinuxGet::Status ls; LinuxGet::GetStatus(&ls);
        if(ls.running || ls.phase == LinuxGet::PH_DONE || ls.phase == LinuxGet::PH_FAILED || ls.phase == LinuxGet::PH_CANCELLED){
            if(Drawing() && ls.running) Graphics::RequestFrameAt(Timer::GetRealMs() + 250);
            Group("Download");
            const char* who = ls.distro == VMHost::DISTRO_DEBIAN ? "Debian" : (ls.distro == VMHost::DISTRO_ALPINE ? "Alpine Linux" : "Drivers");
            if(ls.running){
                char line[96]; StrCpy(line, ls.label, 96);
                if(line[0] >= 'a' && line[0] <= 'z') line[0] = (char)(line[0] - 32);
                Meter(who, line, ls.pct);
                char b[96], t[24];
                size_str(ls.bytes, b, 96); StrApp(b, " fetched", 96);
                if(ls.rate > 1024){ StrApp(b, ", ", 96); size_str(ls.rate, t, 24); StrApp(b, t, 96); StrApp(b, "/s", 96); }
                Info("Downloaded", b, ls.steps ? "The builder's step is shown above" : nullptr);
                if(ls.detail[0]) Info("Last line", ls.detail);
                if(Button("Stop", "Stop", BTN_SECONDARY, "Keeps what is fetched; Download picks up from there")) LinuxGet::Cancel();
            } else if(ls.phase == LinuxGet::PH_DONE){
                Info(who, ls.guest_ok ? "Ready" : "Done", ls.fw_files ? (ls.fw_ok ? "The driver files are in place too" : "Some driver files did not download") : nullptr, T().success);
            } else {
                Info(who, ls.phase == LinuxGet::PH_CANCELLED ? "Stopped" : "Not finished", ls.detail[0] ? ls.detail : nullptr, T().warn);
            }
            EndGroup();
        }
    }

    if(VMHost::SelectedDistro() == VMHost::DISTRO_OWN)
        own_group(vi.state != VMHost::VMH_OFF && vi.state != VMHost::VMH_FAILED);

    Group("Status");
    {
        const char* st = "Stopped";
        uint32_t dot = T().text3;
        const char* why = nullptr;
        switch(vi.state){
            case VMHost::VMH_STARTING: st = "Starting"; dot = T().warn; break;
            case VMHost::VMH_RUNNING:  st = vi.agent ? "Running" : "Booting"; dot = vi.agent ? T().success : T().warn; break;
            case VMHost::VMH_STOPPING: st = VMHost::StopWaitsForBoot() ? "Will stop once started" : "Shutting down"; dot = T().warn; break;
            case VMHost::VMH_FAILED:
                st = vi.loop_stopped ? "Stopped, crash loop" : "Failed";
                dot = T().danger;
                why = vi.loop_stopped ? "It rebooted 4 times in 2 minutes (kernel panic?). Start tries again."
                                      : (vi.error && vi.error[0] ? vi.error : nullptr);
                break;
            default:
                if(vi.start_pending){ st = "Starting soon"; dot = T().warn; }
                break;
        }
        if(!why && vi.state == VMHost::VMH_OFF && !vi.start_pending)
            why = s_auto ? "Starts by itself after the next login" : nullptr;
        Info("State", st, why, dot);
        // one row set while the vm is up or on its way (a restart passes
        // through off), so the page does not jump while it changes state
        bool active = (vi.state != VMHost::VMH_OFF && vi.state != VMHost::VMH_FAILED) || vi.start_pending;
        if(active){
            if(running) uptime_str(vi.uptime_ms, buf, 96); else StrCpy(buf, "Not yet", 96);
            Info("Uptime", buf);
            bool differs = vi.ram_mb && (int)vi.ram_mb != (int)VMHost::ConfiguredRamMb();
            if(vi.ram_mb) ram_str((int)vi.ram_mb, buf, 96); else StrCpy(buf, "Not yet", 96);
            Info("Memory, at most", buf, differs ? "Restart Linux to use the new memory size" : "Only what it uses is taken");
            // a stop asked before the guest is up waits for it; then the plug button says what it does now
            const bool waits = VMHost::StopWaitsForBoot();
            const char* bt[3] = { waits ? "Stop now" : "Pull the plug", "Restart", "Shut down" }; static const int bk[3] = { BTN_DESTRUCTIVE, BTN_SECONDARY, BTN_SECONDARY };
            const int hit = Buttons(bt, bk, 3);
            if(hit == 0) VMHost::Kill();
            if(hit == 1) VMHost::Restart();
            if(hit == 2) VMHost::Stop();
        } else if(Button("Ready when you are", "Start it", BTN_PRIMARY, nullptr)){
            if(!VMHost::Start(VMHost::SelectedDistro(), 0)) Graphics::MarkUIDirty();
        }
        if(Button("Its terminal", "Open", BTN_SECONDARY)) AlpineTerminal::Open();
    }
    EndGroup();

    Group("Starts");
    {
        static const char* const kStart[] = { "When needed", "At login" };
        if(Segmented("Starts", kStart, 2, &s_auto)){
            save_int("linux.autostart", s_auto);
        }
    }
    EndGroup();

    Group("Memory", "It only takes what it uses and gives it back.");
    {
        // memory is only taken when linux touches it and comes back when it is free,
        // and its processors are threads like any other. a limit is optional.
        static const char* const kSize[] = { "No limit", "A limit" };
        if(Segmented("At most", kSize, 2, &s_limit)){
            save_int("linux.ram_mb", s_limit ? s_ram : 0);
            save_int("linux.cpus", s_limit ? s_cpus : 0);
            if(!s_limit) s_ram = (int)VMHost::ConfiguredRamMb();
        }
        if(s_limit){
            ram_str(s_ram, buf, 96);
            if(Slider("Memory", &s_ram, s_ram_lo, s_ram_hi, 128, buf) && Committed())
                save_int("linux.ram_mb", s_ram);
            IntToStr(s_cpus, buf, 96);
            if(Slider("Processors", &s_cpus, 1, s_cpus_hi, 1, buf) && Committed())
                save_int("linux.cpus", s_cpus);
        }
        if(VMHost::RamFromCmdline()){
            ram_str((int)VMHost::ConfiguredRamMb(), buf, 96);
            Info("Boot option kurono.vmram", buf, "Overrides the memory setting until the next restart", T().warn);
        }
    }
    EndGroup();

    Group("Disk");
    {
        const VMHost::DistroDesc* d = VMHost::GetDistro(VMHost::SelectedDistro());
        // where the guest lives: its own partition, or a disk file inside KURONO
        OwnLinux::Found of;
        if(VMHost::SelectedDistro() == VMHost::DISTRO_OWN){
            if(OwnLinux::Get(OwnLinux::Chosen(), &of)){
                size_str(of.size_bytes, buf, 96);
                own_sub(of, sub, 128);
                StrApp(sub, OwnLinux::WriteThrough() ? ", written to directly" : ", only read", 128);
                Info("Linux disk", buf, sub);
            } else Info("Linux disk", "Not found", "No installed Linux on this disk", T().warn);
        } else if(s_img_part){
            const char* pw = nullptr;
            DiskLog::GuestPartition(nullptr, 0, &pw);
            StrCpy(sub, "Its own partition, KURONO-LINUX", 128);
            if(s_img_why == 0){ size_str(s_img_bytes, buf, 96); Info("Linux disk", buf, sub); }
            else { StrApp(sub, ": ", 128); StrApp(sub, pw && pw[0] ? pw : "not found", 128); Info("Linux disk", "Not found", sub, T().warn); }
        } else {
            StrCpy(sub, d->image_name, 128); StrApp(sub, " inside the KURONO partition", 128);
            if(s_img_why == 0){ size_str(s_img_bytes, buf, 96); Info("Linux disk", buf, sub); }
            else Info("Linux disk", s_img_why == 2 ? "Fragmented" : "Not found", sub, T().warn);
        }
        if(s_df_total_kb && s_q_gen == VMHost::Generation() && running){
            uint64_t t = s_df_total_kb * 1024, u = s_df_used_kb * 1024;
            char tb[24]; size_str(u, buf, 96); StrApp(buf, " of ", 96); size_str(t, tb, 24); StrApp(buf, tb, 96);
            Meter("Used inside Linux", buf, (int)(s_df_used_kb * 100 / s_df_total_kb));
        } else {
            Info("Used inside Linux", running ? (s_q_state == 4 ? "Unknown" : "Checking...") : "Start Linux to see");
        }
    }
    EndGroup();

    // opt-in (kurono.grubentry=1).
    if(GrubEntry::Enabled()){
        Group("Linux boot menu");
        const int gr = GrubEntry::LastResult();
        const char* gw = GrubEntry::LastWhy();
        Info("Kurono in the Linux boot menu",
             gr < 0 ? "Not added yet" : (gr ? "Entry written" : "Not written"),
             gw[0] ? gw
                   : "Writes /boot/grub/custom.cfg on the ext4 partition that holds /boot. No other file is touched");
        if(Button("Kurono in the Linux boot menu", "Add entry", BTN_SECONDARY,
                  "Only a clean ext4 /boot; nothing is written if it is not")){
            char scratch[8];
            GrubEntry::Write(scratch, sizeof(scratch));
            Graphics::MarkUIDirty();
        }
        EndGroup();
    }

    Group("Apps");
    {
        bool fresh = running && s_q_gen == VMHost::Generation() && s_q_state == 3;
        if(fresh && s_app_count > 0){
            for(int i = 0; i < s_app_count; i++){
                PushId(100 + i);
                s_app_dock[i] = dock_find(s_apps[i].exec) >= 0;
                if(Toggle(s_apps[i].name, &s_app_dock[i], "Show in dock")) dock_set(s_apps[i], s_app_dock[i]);
                PopId();
            }
        } else if(fresh){
            Info("Linux apps", "None installed", "Install one in the terminal, for example: apk add foot");
        } else {
            int pinned = 0;
            for(int i = 0; i < DOCK_SLOTS; i++) if(s_dock_exec[i][0]) pinned++;
            IntToStr(pinned, buf, 96); StrApp(buf, " in the dock", 96);
            Info("Linux apps", running ? "Checking..." : buf, running ? nullptr : "Start Linux to see all its apps");
        }
    }
    EndGroup();
}

extern const SettingsModule g_linux_module = {
    "linux", "Linux", "", linux_on_show, nullptr, nullptr, nullptr, linux_build
};

// desktop hooks (settings_linux.h)
bool LinuxSettings::ShowLinuxTile(){ return VMHost::Enabled(); }
int LinuxSettings::DockAppCount(){
    if(!s_dock_loaded) dock_load();
    if(!VMHost::Enabled()) return 0;
    int n = 0;
    for(int i = 0; i < DOCK_SLOTS; i++) if(s_dock_exec[i][0]) n++;
    return n;
}
static int nth_slot(int i){
    for(int s = 0; s < DOCK_SLOTS; s++) if(s_dock_exec[s][0] && i-- == 0) return s;
    return -1;
}
const char* LinuxSettings::DockAppName(int i){
    int s = nth_slot(i);
    return s >= 0 ? s_dock_name[s] : "";
}
void LinuxSettings::LaunchDockApp(int i){
    int s = nth_slot(i);
    if(s < 0 || !VMHost::Enabled()) return;
    ensure_worker();
    if(!s_worker) return;
    VMHost::State st = VMHost::GetState();
    if(st == VMHost::VMH_OFF || st == VMHost::VMH_FAILED) VMHost::Start(VMHost::SelectedDistro(), 0);
    s_launch = s;
}
bool LinuxSettings::DockHas(const char* exec){
    if(!s_dock_loaded) dock_load();
    return exec && dock_find(exec) >= 0;
}
bool LinuxSettings::DockSet(const char* name, const char* exec, bool on){
    if(!exec || !exec[0] || !name) return false;
    GuestApp a; a.id[0] = 0;
    int i = 0; while(name[i] && i < 31){ a.name[i] = name[i]; i++; } a.name[i] = 0;
    i = 0; while(exec[i] && i < 47){ a.exec[i] = exec[i]; i++; } a.exec[i] = 0;
    if(exec[i]) return false;                 // does not fit a slot
    if(!s_dock_loaded) dock_load();
    if(on && dock_find(a.exec) < 0){
        int f = 0; while(f < DOCK_SLOTS && s_dock_exec[f][0]) f++;
        if(f >= DOCK_SLOTS) return false;     // full
    }
    dock_set(a, on);
    return true;
}
void LinuxSettings::OpenPage(){ SystemSettings::OpenPage("linux"); }
bool LinuxSettings::LaunchTerminal(const char* cmd){
    if(!VMHost::Enabled()) return false;
    {
        SpinLockGuard g(s_termq_lock);
        int next = (s_termq_head + 1) % TERMQ_N;
        if(next == s_termq_tail) return false;
        StrCpy(s_termq[s_termq_head], cmd ? cmd : "", TERMQ_CMD);
        s_termq_head = next;
    }
    ensure_worker();
    VMHost::State st = VMHost::GetState();
    if(st == VMHost::VMH_OFF || st == VMHost::VMH_FAILED) VMHost::Start(VMHost::SelectedDistro(), 0);
    return true;
}
// end of file.
