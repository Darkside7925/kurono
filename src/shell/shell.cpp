#include "../kernel/guard_test.h"
#include "../ui/emoji_kernel.h"
#include "../ui/kcast.h"   // screen sharing overlay and picker input
#include "../system/fault_screen.h"
#include "../system/print_service.h"   // printing
#include "../fs/pathbuf.h"
#include "../system/kernel_slots.h"   // kslot command
#include "../system/recovery_copy.h"   // kos recovery
#include "../system/kos.h"            // kos command
#include "../system/kswap.h"          // kos swap
#include "../system/error_screen.h"   // errscreen command
#include "../kernel/panic.h"   // the panic framebuffer for kscreen
#include "../kernel/kscreen.h"   // the kscreen preview command
#include "../apps/system_settings.h"   // the settings command
#include "shell.h"
#include "clistyle.h"
#include "../system/kasset.h"   // on-demand assets
#include "linux_cmds.h"
#include "windows_cmds.h"
#include "../system/conduit.h"
#include "../system/power.h"
#include "../system/ui_config.h"
#include "../ui/desktop.h"
#include "../ui/boot_anim.h"
#include "../system/setup_screen.h"
#include "../ui/lockscreen.h"   // the entry overlay
#include "../system/screen_power.h"
#include "../ui/camera_prompt.h"   // the camera question dims the whole output
#include "../fs/kfs.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"   // mount-aware tree removal
#include "../fs/persist.h"
#include "../fs/datafs.h"   // SyncAll before a profile rename
#include "../linux/ext4.h"
#include "../kernel/heap.h"
#include "../kernel/memboot.h"   // memboot: boot ram census
#include "../kernel/userspace.h"
#include "../kernel/elf_loader.h"
#include "../linux/linux_syscall.h"
#include "../apps/denji_app.h"
#include "../kui/kui_kernel.h"   // ring-3 kui apps
namespace kui { namespace Launch { bool Open(const char* path); } }   // kui/kui_launch.cpp
#include "../apps/firefox_launcher.h"
#include "../system/claude_host.h"
#include "../system/opencode_host.h"
#include "../drivers/disklog.h"
#include "../drivers/usb.h"
#include "../drivers/hwinfo.h"
#include "../apps/terminal.h"
#include "../packages/pkgmgr.h"
#include "../system/kpkg_daemon.h"
#include "../linux/ld_kurono.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../proc/kernel_processes.h"
#include "../proc/kernel_locks.h"   // g_input_lock: shared with the input/gui pollers
#include "../proc/spinlock.h"
#include "../kernel/dbgwatch.h"   // kurono.envwatch
#include "../kernel/vmm.h"   // kurono.envwatch: stack-top frame
extern bool g_envwatch;   // kurono.envwatch=1, kurono_kernel.cpp
char g_ff_prefs[200] = {0};    // kurono.ffpref=NAME:VALUE,...
bool g_ff_e10s = false;        // kurono.ffe10s=1: let firefox run content processes (default: the launcher's kill switch)
char g_ff_log[64] = {0};       // kurono.fflog=SPEC
char g_ff_httplog[48] = {0};   // kurono.ffhttplog=SUBSTR
// firefox workaround prefs that slow it; a set bit keeps its old values
// (kurono.ffbrake=N, 255 = all): 1 http cache, 2 conn limits, prefetch, 4 gc, 8 webrender threads
// 16 single-thread style/parser/apz/repaints, 32 fixed 60 hz, 64 cache deleted, 128 focus test.
int g_ff_brake = 0;
bool g_ff_run_owner = true;    // kurono.ffrunowner=0: leave $XDG_RUNTIME_DIR owned by root
bool FfPkgStampDiffers();   // packages/pkgmgr.cpp: FIREFOX.TAR differs from the installed package
bool FfNextWanted();        // packages/pkgmgr.cpp
int  FfInstalledMajor();
bool FfNextUsable();        // packages/pkgmgr.cpp: FFNEXT.TAR is chosen and whole
bool FfNextRefused();       // packages/pkgmgr.cpp: a profile copy did not fit
void FfNextRefuse();
void FfNextRefusalClear();
extern int g_ff_channel;
// the profile folder of the installed firefox. 140 keeps kurono.default, a newer
// one gets kurono.ff<major> so it never touches that profile.
static char g_ff_profile[16] = "kurono.default";
static const char* ffp(const char* s) {
    static char buf[4][768];
    static int turn;
    char* out = buf[turn = (turn + 1) & 3];
    int n = 0;
    while (*s && n < 750) {
        const char* k = "kurono.default";
        int i = 0;
        while (k[i] && s[i] == k[i]) i++;
        if (!k[i]) {
            for (const char* q = g_ff_profile; *q && n < 750; q++) out[n++] = *q;
            s += i;
        } else {
            out[n++] = *s++;
        }
    }
    out[n] = 0;
    return out;
}
bool g_ff_unload_keep = true;   // kurono.ffunload=0: old: drop the tree at exit even if the next save then deletes it
bool g_ff_auto_reinstall = true;   // kurono.ffautoreinstall=0: keep the saved install even when FIREFOX.TAR changed
bool g_ff_reinstall = false;   // kurono.ffreinstall=1: skip the saved install, reinstall (FIREFOX.TAR first)
bool g_ff_codecs = true;        // kurono.ffcodecs=0: no h.264, hevc, aac or mp3 for firefox.
bool g_ff_audioipc = false;     // kurono.ffaudioipc=1: firefox remotes content audio through the parent
bool g_ff_inproc_dec = true;   // kurono.ffinprocdec=0: back to the firefox default (no in-process decoders)
#include "../media/embedded_media.h"
#include "../system/openwith.h"
bool KuiLaunchQueueOpen(const char* path);   // kui_launch.cpp
#include "../userprogs/embedded_userprogs.h"   // ffmpeg on-demand symbols
#include "../drivers/serial.h"
#include "../drivers/hda.h"
#include "../drivers/audio_server.h"
#include "../drivers/usb_audio.h"
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"   // `display` command
#include "../drivers/gpu_probe.h"
#include "../drivers/intel_display_probe.h"   // `gpuprobe`
#include "../drivers/intel_dp_aux.h"          // `gpuaux`
#include "../drivers/intel_modeset.h"         // `gpumode`
#include "../hyper/load.h"
#include "../hyper/hyper.h"
#include "../ui/frame_pacer.h"                // pacer cap follows a live rate switch
#include "../drivers/intel_accel.h"           // `gpuaccel` + hardware cursor pump hook
#include "../drivers/intel_gt.h"              // `gpuaccel gttest`
#include "../ui/gfx_bench.h"                 // `gfxbench`
#include "../ui/gfx_trace.h"                 // `gfxtrace`
#include "../drivers/nvidia_gpu.h"
#include "../drivers/amd_gpu.h"
#include "../drivers/intel_gpu.h"
#include "../drivers/display_mgr.h"
#include "../hal/hal.h"
#include "../hal/cpufreq.h"
#include "../drivers/cpu_detect.h"   // IsHypervisor: firefox default url
#include "../system/screenshot.h"
#include "../ui/notification.h"
#include "../kernel/time.h"
#include "../drivers/timer.h"
#include "../linux/linux_netbridge.h"
// Note: PumpUI must advance TimeManager so wallclock-based loops
// (Time::GetTicks via TimeManager::monotonic_ms) don't freeze while a
// shell command blocks the kernel main loop.
#include "../system/user_mgmt.h"
#include "../virt/hypervisor.h"
#include "../media/codec.h"
#include "../apps/denji_app.h"
#include "../virt/virtio_gpu_host.h"
#include "../virt/vpci.h"
#include "../virt/pci_passthrough.h"
#include "../drivers/mouse.h"
#include "../drivers/keyboard.h"
#include "../ui/wayland_server.h"   // route scroll to the surface under the pointer
#include "../ui/gui_lock.h"         // g_gui_lock: this pump vs the gui render
#include "../system/input_manager.h"
#include "../security/ken.h"   // ken policy / passwd commands
#include "../security/ksa.h"    // ksa status for `ken policy`
#include "../kcl/kcl.h"
#include "../kernel/taskmem.h"   // kurono.taskmem=1 app scopes
// test rig globals, defined in hal/hal.cpp
extern volatile uint32_t g_ffcrash_secs;
extern volatile uint64_t g_ffcrash_as, g_ffcrash_at;
extern volatile int g_ffreopen_left;

//  kurono shell implementation

CmdEnvironment KuronoShell::current_env = ENV_KURONO;
ShellCommand KuronoShell::commands[SHELL_MAX_COMMANDS];
int KuronoShell::command_count = 0;

// set by a handler that has an exit status (kos, vm xrun); /dev/kshell hands it
// to kcmd. one slot per calling task: kshell commands run in their caller's
// syscall and may block (vm xrun, kos install), so keep one slot per calling task.
namespace {
struct ExitSlot { void* who; int st; };
ExitSlot g_exit_slots[32];
volatile int g_exit_lock = 0;
void exit_lock() { while (__atomic_exchange_n(&g_exit_lock, 1, __ATOMIC_ACQUIRE)) __asm__ __volatile__("pause"); }
void exit_unlock() { __atomic_store_n(&g_exit_lock, 0, __ATOMIC_RELEASE); }
}
void KuronoShell::SetExitStatus(int st) {
    void* me = (void*)Scheduler::GetCurrentProcess();
    exit_lock();
    int free_i = -1, hit = -1;
    for (int i = 0; i < 32; i++) {
        if (g_exit_slots[i].who == me) { hit = i; break; }
        if (!g_exit_slots[i].who && free_i < 0) free_i = i;
    }
    int i = hit >= 0 ? hit : free_i;
    if (i < 0) i = 0;   // full: recycle (a stale status is the worst case)
    if (st) { g_exit_slots[i].who = me; g_exit_slots[i].st = st; }
    else if (hit >= 0) g_exit_slots[hit].who = nullptr;
    exit_unlock();
}
int KuronoShell::TakeExitStatus() {
    void* me = (void*)Scheduler::GetCurrentProcess();
    int st = 0;
    exit_lock();
    for (int i = 0; i < 32; i++)
        if (g_exit_slots[i].who == me) { st = g_exit_slots[i].st; g_exit_slots[i].who = nullptr; break; }
    exit_unlock();
    return st;
}
// what a pipe feeds the running command. per task, terminals run side by side.
// quiet: the segment's output goes into the pipe, not to the terminal
namespace {
struct PipeSlot { void* who; const char* data; int len; bool quiet; };
PipeSlot g_pipe_slots[16];
void* pipe_me() {
    void* me = (void*)Scheduler::GetCurrentProcess();
    return me ? me : (void*)1;
}
PipeSlot* pipe_cur() {
    void* me = pipe_me();
    for (int i = 0; i < 16; i++) if (g_pipe_slots[i].who == me) return &g_pipe_slots[i];
    return nullptr;
}
PipeSlot* pipe_claim() {
    void* me = pipe_me();
    exit_lock();
    PipeSlot* s = nullptr;
    for (int i = 0; i < 16 && !s; i++)
        if (!g_pipe_slots[i].who) { s = &g_pipe_slots[i]; s->who = me; s->data = nullptr; s->len = 0; s->quiet = false; }
    exit_unlock();
    return s;
}
}
const char* KuronoShell::PipeInput(int* len) {
    PipeSlot* s = pipe_cur();
    if (len) *len = s && s->data ? s->len : 0;
    return s ? s->data : nullptr;
}
bool KuronoShell::PipedOutput() {
    PipeSlot* s = pipe_cur();
    return s && s->quiet;
}
ShellAlias KuronoShell::aliases[SHELL_MAX_ALIAS];
int KuronoShell::alias_count = 0;
char KuronoShell::history[SHELL_MAX_HIST][SHELL_MAX_CMD];
int KuronoShell::history_count = 0;
int KuronoShell::history_index = 0;
ShellVar KuronoShell::vars[SHELL_MAX_VARS];
int KuronoShell::var_count = 0;
bool KuronoShell::conflict_pending = false;
ShellCommand* KuronoShell::conflict_choices[8] = {nullptr};
uint8_t KuronoShell::conflict_backend[8] = {0};
int KuronoShell::conflict_count = 0;
char KuronoShell::conflict_cmdline[SHELL_MAX_CMD] = {0};
bool KuronoShell::pwsh_available = false;
char KuronoShell::alpine_cmd_cache[4096] = {0};
bool KuronoShell::alpine_cmd_cached = false;

static ShellOutputChunkCallback g_shell_chunk_cb = nullptr;
static void* g_shell_chunk_udata = nullptr;
static bool g_shell_incremental_used = false;
static volatile bool g_shell_cancel_requested = false;

static int slen(const char* s) { int n = 0; while (s[n]) n++; return n; }

static void scpy(char* d, const char* s, int max) {
    int i = 0; while (s[i] && i < max - 1) { d[i] = s[i]; i++; } d[i] = 0;
}

static void scat(char* d, const char* s, int max) {
    int dl = slen(d); int i = 0;
    while (s[i] && dl + i < max - 1) { d[dl + i] = s[i]; i++; }
    d[dl + i] = 0;
}

static bool seq(const char* a, const char* b) {
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == 0 && *b == 0;
}

static bool shas(const char* s, const char* part) {
    for (; *s; s++) { int k = 0; while (part[k] && s[k] == part[k]) k++; if (!part[k]) return true; }
    return false;
}
static bool sstart(const char* s, const char* prefix) {
    while (*prefix) { if (*s != *prefix) return false; s++; prefix++; }
    return true;
}

static bool should_show_guest_command(const char* name) {
    bool enabled = Hypervisor::IsLinuxGuestEnabled();
    LinuxGuestProfile profile = Hypervisor::GetLinuxGuestProfile();

    // ken's aliases stay callable but are not advertised in the help list.
    if (seq(name, "supr") || seq(name, "sudo") || seq(name, "ken")) return false;   // ken: old name of amdo

    if (seq(name, "alpine") || seq(name, "apk") || seq(name, "ffmpeg") ||
        seq(name, "ffprobe") || seq(name, "pwsh-setup")) {
        return enabled && profile == LINUX_GUEST_ALPINE;
    }
    if (seq(name, "debian") || seq(name, "apt")) {
        return enabled && profile == LINUX_GUEST_DEBIAN;
    }
    return true;
}

static int sappend(char* buf, int pos, int max, const char* str) {
    while (*str && pos < max - 1) buf[pos++] = *str++;
    buf[pos] = 0;
    return pos;
}

static int sappend_char(char* buf, int pos, int max, char c) {
    if (pos < max - 1) { buf[pos++] = c; buf[pos] = 0; }
    return pos;
}

static int sappend_int(char* buf, int pos, int max, int val) {
    if (val < 0) { pos = sappend_char(buf, pos, max, '-'); val = -val; }
    if (val == 0) return sappend_char(buf, pos, max, '0');
    char tmp[12]; int ti = 0;
    while (val > 0) { tmp[ti++] = '0' + (val % 10); val /= 10; }
    while (ti > 0) pos = sappend_char(buf, pos, max, tmp[--ti]);
    return pos;
}

static bool is_space(char c) { return c == ' ' || c == '\t'; }

void KuronoShell::Init() {
    command_count = 0;
    alias_count = 0;
    history_count = 0;
    var_count = 0;
    current_env = ENV_KURONO;

    // session variables
    const char* current_user = UserManager::GetCurrentUsername();
    char home_path[96];
    home_path[0] = 0;
    scpy(home_path, "/home/", 96);
    scat(home_path, current_user, 96);

    SetVar("USER", current_user);
    SetVar("HOME", home_path);
    SetVar("SHELL", "/bin/ksh");
    SetVar("PATH", "/bin:/usr/bin:/kurono/bin");
    SetVar("HOSTNAME", "kurono-machine");
    SetVar("TERM", "kurono-256color");
    SetVar("PWD", home_path);
    SetVar("PS1", "\\u@\\h:\\w$ ");

    RegisterBuiltins();
    SerialLogger::Log("Shell: Initialized\r\n");
}

void KuronoShell::RegisterCommand(const char* name, const char* desc,
                                   CmdEnvironment env, const char* category,
                                   ShellCmdHandler handler) {
    if (command_count >= SHELL_MAX_COMMANDS) {
        SerialLogger::Log("[shell] command table full, dropped ");
        SerialLogger::Log(name);
        SerialLogger::Log("\r\n");
        return;
    }
    ShellCommand& c = commands[command_count++];
    scpy(c.name, name, 32);
    scpy(c.description, desc, 64);
    c.env = env;
    scpy(c.category, category, 16);
    c.handler = handler;
}

ShellCommand* KuronoShell::FindCommand(const char* name) {
    // check aliases first
    const char* real = GetAlias(name);
    if (real) name = real;

    // exact match in current env first
    for (int i = 0; i < command_count; i++) {
        if (seq(commands[i].name, name) && commands[i].env == current_env)
            return &commands[i];
    }
    // then any env
    for (int i = 0; i < command_count; i++) {
        if (seq(commands[i].name, name))
            return &commands[i];
    }
    return nullptr;
}

ShellCommand* KuronoShell::GetCommands() { return commands; }
int KuronoShell::GetCommandCount() { return command_count; }

// find all commands matching a name (for conflict detection)
int KuronoShell::FindAllCommands(const char* name, ShellCommand** results, int max_results) {
    const char* real = GetAlias(name);
    if (real) name = real;
    int count = 0;
    // track which environments we've already found
    bool env_seen[4] = {false, false, false, false};
    for (int i = 0; i < command_count && count < max_results; i++) {
        if (seq(commands[i].name, name)) {
            int e = (int)commands[i].env;
            if (e < 4 && !env_seen[e]) {
                results[count++] = &commands[i];
                env_seen[e] = true;
            }
        }
    }
    return count;
}

// resolve a pending conflict by choosing option 1-n
int KuronoShell::ResolveConflict(int choice, char* output, int max_output) {
    if (!conflict_pending || choice < 1 || choice > conflict_count) {
        return sappend(output, 0, max_output, "Invalid selection.\n");
    }
    conflict_pending = false;

    uint8_t backend = conflict_backend[choice - 1];

    if (backend == CB_ALPINE) {
        int r = RunViaAlpine(conflict_cmdline, output, max_output);
        ConduitBridge::RecordCommand(conflict_cmdline);
        return r;
    }
    if (backend == CB_PWSH) {
        int r = RunViaPwsh(conflict_cmdline, output, max_output);
        ConduitBridge::RecordCommand(conflict_cmdline);
        return r;
    }

    // cb_registered - use the stored shellcommand handler
    ShellCommand* cmd = conflict_choices[choice - 1];
    if (!cmd || !cmd->handler) return 0;

    // parse the original command line for args
    const char* argv[SHELL_MAX_ARGS];
    char words[SHELL_MAX_CMD];
    int argc = ParseArgs(conflict_cmdline, argv, SHELL_MAX_ARGS, words);
    if (argc <= 0) return 0;

    static KuronoShell shell_singleton;
    int r = cmd->handler(&shell_singleton, argc, argv, output, max_output);
    ConduitBridge::RecordCommand(conflict_cmdline);
    return r;
}

CmdEnvironment KuronoShell::GetEnv() { return current_env; }
void KuronoShell::SetEnv(CmdEnvironment e) { current_env = e; }
const char* KuronoShell::EnvName(CmdEnvironment e) {
    switch (e) {
        case ENV_KURONO: return "kurono";
        case ENV_LINUX: return "linux";
        case ENV_WINDOWS: return "windows";
        case ENV_DEBIAN: return "debian";
        default: return "auto";
    }
}

void KuronoShell::SetVar(const char* key, const char* value) {
    for (int i = 0; i < var_count; i++) {
        if (seq(vars[i].key, key)) {
            scpy(vars[i].value, value, 128);
            return;
        }
    }
    if (var_count < SHELL_MAX_VARS) {
        scpy(vars[var_count].key, key, 32);
        scpy(vars[var_count].value, value, 128);
        var_count++;
    }
}

const char* KuronoShell::GetVar(const char* key) {
    for (int i = 0; i < var_count; i++) {
        if (seq(vars[i].key, key)) return vars[i].value;
    }
    return nullptr;
}

void KuronoShell::ExpandVars(const char* input, char* output, int max_len) {
    int o = 0;
    for (int i = 0; input[i] && o < max_len - 1; ) {
        if (input[i] == '$') {
            i++;
            char varname[32];
            int vi = 0;
            bool braced = (input[i] == '{');
            if (braced) i++;
            while (input[i] && ((braced && input[i] != '}') || (!braced && ((input[i] >= 'A' && input[i] <= 'Z') || (input[i] >= 'a' && input[i] <= 'z') || input[i] == '_' || (input[i] >= '0' && input[i] <= '9'))))) {
                if (vi < 31) varname[vi++] = input[i];
                i++;
            }
            varname[vi] = 0;
            if (braced && input[i] == '}') i++;
            const char* val = GetVar(varname);
            if (val) o = sappend(output, o, max_len, val);
        } else {
            output[o++] = input[i++];
        }
    }
    output[o] = 0;
}

void KuronoShell::SetAlias(const char* name, const char* value) {
    for (int i = 0; i < alias_count; i++) {
        if (seq(aliases[i].name, name)) {
            scpy(aliases[i].value, value, 128);
            return;
        }
    }
    if (alias_count < SHELL_MAX_ALIAS) {
        scpy(aliases[alias_count].name, name, 32);
        scpy(aliases[alias_count].value, value, 128);
        alias_count++;
    }
}

const char* KuronoShell::GetAlias(const char* name) {
    for (int i = 0; i < alias_count; i++) {
        if (seq(aliases[i].name, name)) return aliases[i].value;
    }
    return nullptr;
}

void KuronoShell::AddHistory(const char* line) {
    if (!line[0]) return;
    int idx = history_count % SHELL_MAX_HIST;
    scpy(history[idx], line, SHELL_MAX_CMD);
    history_count++;
}

const char* KuronoShell::GetHistory(int index) {
    if (index < 0 || index >= history_count) return "";
    int total = history_count < SHELL_MAX_HIST ? history_count : SHELL_MAX_HIST;
    int start = history_count > SHELL_MAX_HIST ? history_count - SHELL_MAX_HIST : 0;
    if (index < start || index >= history_count) return "";
    return history[index % SHELL_MAX_HIST];
}

int KuronoShell::GetHistoryCount() {
    return history_count < SHELL_MAX_HIST ? history_count : SHELL_MAX_HIST;
}

// the words stay in arg_buf, which the caller keeps as long as the command runs;
// one buffer per shell is required because another shell can open while a
// command is still using its arguments.
int KuronoShell::ParseArgs(const char* line, const char** argv, int max_args, char (&arg_buf)[SHELL_MAX_CMD]) {
    scpy(arg_buf, line, SHELL_MAX_CMD);
    for (int n = 0; line[n]; n++) if (n >= SHELL_MAX_CMD - 1) return -1;   // cut: refuse

    int argc = 0;
    int i = 0;
    while (arg_buf[i]) {
        while (is_space(arg_buf[i])) i++;
        if (!arg_buf[i]) break;
        if (argc >= max_args) return -1;   // never run with some of the arguments

        if (arg_buf[i] == '"') {
            i++;
            argv[argc++] = &arg_buf[i];
            while (arg_buf[i] && arg_buf[i] != '"') i++;
            if (arg_buf[i]) arg_buf[i++] = 0;
        } else if (arg_buf[i] == '\'') {
            i++;
            argv[argc++] = &arg_buf[i];
            while (arg_buf[i] && arg_buf[i] != '\'') i++;
            if (arg_buf[i]) arg_buf[i++] = 0;
        } else {
            argv[argc++] = &arg_buf[i];
            while (arg_buf[i] && !is_space(arg_buf[i])) i++;
            if (arg_buf[i]) arg_buf[i++] = 0;
        }
    }
    return argc;
}

void KuronoShell::ProcessLine(const char* line, char* output, int max_output) {
    Execute(line, output, max_output);
}

void KuronoShell::SetOutputChunkCallback(ShellOutputChunkCallback fn, void* udata) {
    g_shell_chunk_cb = fn;
    g_shell_chunk_udata = udata;
}

void KuronoShell::ClearOutputChunkCallback() {
    g_shell_chunk_cb = nullptr;
    g_shell_chunk_udata = nullptr;
}

// sched=2 per-worker shell context (see shell.h).
struct ShellWorkerCtx { void* kproc; volatile bool cancel; bool inc_used; };
static ShellWorkerCtx g_shctx[8];
static ShellWorkerCtx* shctx_cur() {
    if (!Scheduler::SchedV2()) return nullptr;
    void* me = (void*)Scheduler::GetCurrentProcess();
    if (!me) return nullptr;
    for (int i = 0; i < 8; i++) if (g_shctx[i].kproc == me) return &g_shctx[i];
    return nullptr;
}
void KuronoShell::RegisterWorkerContext() {
    void* me = (void*)Scheduler::GetCurrentProcess();
    if (!me || shctx_cur()) return;
    for (int i = 0; i < 8; i++)
        if (!g_shctx[i].kproc) { g_shctx[i].cancel = false; g_shctx[i].inc_used = false; g_shctx[i].kproc = me; return; }
}
void KuronoShell::RequestCommandCancelFor(void* worker_kproc) {
    for (int i = 0; i < 8; i++) if (worker_kproc && g_shctx[i].kproc == worker_kproc) g_shctx[i].cancel = true;
}

void KuronoShell::EmitIncrementalRange(const char* buf, int from, int to_exclusive) {
    if (!g_shell_chunk_cb || !buf || from >= to_exclusive || to_exclusive < from)
        return;
    if (PipeSlot* ps = pipe_cur()) if (ps->quiet) return;
    if (ShellWorkerCtx* c = shctx_cur()) c->inc_used = true;
    else g_shell_incremental_used = true;
    constexpr int kChunk = 256;
    while (from < to_exclusive) {
        int n = to_exclusive - from;
        if (n > kChunk) n = kChunk;
        g_shell_chunk_cb(g_shell_chunk_udata, buf + from, n);
        from += n;
    }
}

bool KuronoShell::TakeIncrementalOutputUsed() {
    if (ShellWorkerCtx* c = shctx_cur()) { bool u = c->inc_used; c->inc_used = false; return u; }
    bool used = g_shell_incremental_used;
    g_shell_incremental_used = false;
    return used;
}

void KuronoShell::ClearCommandCancel() {
    if (ShellWorkerCtx* c = shctx_cur()) { c->cancel = false; return; }
    g_shell_cancel_requested = false;
}
void KuronoShell::RequestCommandCancel() {
    if (ShellWorkerCtx* c = shctx_cur()) { c->cancel = true; return; }
    g_shell_cancel_requested = true;
}
bool KuronoShell::IsCommandCancelRequested() {
    if (ShellWorkerCtx* c = shctx_cur()) return c->cancel;
    return g_shell_cancel_requested;
}

extern "C" void ff_main_ring_dump();
// firefox jit tier (kurono.ffjit=N on the boot cmdline). default 4 uses all tiers:
// baseline, ion, wasm; kurono.ffjit=0 is interpreter-only.
static int g_ff_jit_level = 4;
void KuronoShell::SetFirefoxJit(int level) { g_ff_jit_level = level; }
int  KuronoShell::GetFirefoxJit()          { return g_ff_jit_level; }

// set only for the duration of PumpModalUI(): lets the pump run while a ksa
// prompt is up and makes it route input to the prompt instead of the desktop.
//
static bool g_pump_modal = false;

void KuronoShell::PumpUI() {
    static bool reentrant = false;
    static uint32_t last_pump_ms = 0;
    if (reentrant) return;

    // this is bsp only, because an ungated firefox thread on an ap could drive the ui
    // pipeline beside the gui; with kurono.svccpu this pump would be a second pipeline.
    if (Scheduler::UiCpu() != 0 && !g_pump_modal) {
        if (SMP::CpuIndex() == Scheduler::UiCpu()) Scheduler::CondResched();
        return;
    }
    if (SMP::CpuIndex() != 0) return;
    // a modal normally stands the generic pump down; the modal's own waiter
    // uses PumpModalUI() to opt back in, and a starved gui lets this shared
    // pump composite + service the modal as the fallback.
    if (KSA::SecureDesktopActive() && !g_pump_modal && !KSA::ModalActive()) return;
    TaskMem::UiScope _tmui;   // kurono.taskmem=1: desktop work riding another task's syscall is the gui's

    /* Always advance the wallclock so Time::GetTicks() (consumed by ping/DNS/etc.)
       keeps moving even while a synchronous shell command blocks the kernel
       main loop. Throttling only the heavy UI work below. */
    uint32_t real_elapsed = Timer::ElapsedSinceLast();
    if (real_elapsed > 0)
        TimeManager::AdvanceByMs(real_elapsed);

    // the gui loop is parked on purpose: no desktop over a lock or a dark screen
    if (LockScreen::IsUp() || ScreenPower::IsOff()) return;

    // this pump is only for a starved or blocked gui, detected by a heartbeat older
    // than 100 ms. it does not yield because PumpUI runs with kls_lock held on every bsp syscall.
    if (!g_pump_modal) {
        uint32_t hb = KernelProcesses::LastGuiFrameMs();
        if (hb != 0 && (uint32_t)(Timer::GetRealMs() - hb) < 100u) return;
    }

    uint32_t now_ms = Timer::GetRealMs();
    if ((uint32_t)(now_ms - last_pump_ms) < 16u) return;
    last_pump_ms = now_ms;
    reentrant = true;

    // this pump and the gui render both mutate window and taskbar state, so it takes
    // g_gui_lock for the whole body. kls then gui is the legal order.
    GuiLockGuard _guig;

    // while firefox is up this pump services input because the input and gui processes
    // are starved. it polls the devices here and takes g_input_lock.
    {
        SpinLockCpuGuard guard(g_input_lock);
        Keyboard::Poll();
        Mouse::Poll();
        // usb hid is only read by InputProcess, which starves while a ring-3 program owns the
        // bsp: on a machine whose keyboard and mouse are usb (real laptops) input went dead
        // the moment claude or firefox started. ps/2 hid this in the vm.
        USB::PollHID();
    }

    // the same starvation stops the audio pump and the log worker.
    AudioServer::LockedTick();
    {
        static uint32_t s_last_flush_ms = 0;
        static uint32_t s_pumps = 0;
        s_pumps++;
        if ((uint32_t)(now_ms - s_last_flush_ms) >= 5000u) {
            SerialLogger::Log("[pump] ui pumps in last window ");
            SerialLogger::LogDec((int)s_pumps);
            SerialLogger::Log("\r\n");
            s_pumps = 0;
            s_last_flush_ms = now_ms;
            HwInfo::Heartbeat();
            DiskLog::Flush();
        }
    }

    // while a ksa modal is up the devices still feed the shared rings, but the
    // prompt consumes them - not the desktop behind it.
    bool modal = KSA::ModalActive();
    if (!modal) InputManager::Poll();
    if (modal) {
        KSA::PumpPromptInput();
    } else if (KCast::PickerActive()) {
        while (Mouse::HasEvent()) Mouse::GetEvent();
        KCast::HandlePointer(Mouse::mx, Mouse::my, Mouse::IsLeftDown(), Mouse::LeftClicked());
        while (Keyboard::HasChar()) Keyboard::GetChar();
        Graphics::MarkUIDirty();
    } else if (SetupScreen::Active()) {
        SetupScreen::PumpInput();   // the setup covers the desktop and takes the input
    } else {

    int scroll_delta = 0;
    while (Mouse::HasEvent()) {
        Mouse::Event mevt = Mouse::GetEvent();
        if (mevt.type == 3) {
            scroll_delta += mevt.dz;
            continue;
        }
        if (mevt.type == 1 || mevt.type == 2) {
            WindowManager::HandlePointerButton(mevt.x, mevt.y,
                                               (int)mevt.button,
                                               mevt.type == 1);
        }
    }

    WindowManager::HandlePointerMove(Mouse::mx, Mouse::my);

    // Drain keyboard chars through the desktop environment - mirrors the
    // kernel main loop's input pattern so keystrokes reach the focused
    // window even while a shell command blocks the main loop.
    {
        char kb = 0;
        if (Keyboard::HasChar()) kb = Keyboard::GetChar();
        DesktopEnvironment::HandleInput(Mouse::mx, Mouse::my,
                                        Mouse::IsLeftDown(),
                                        Mouse::LeftClicked(), kb);
        while (Keyboard::HasChar()) {
            kb = Keyboard::GetChar();
            // real held state, not false: a hardcoded false here spuriously
            // toggled the wl_pointer button edge mid-hold = double clicks.
            DesktopEnvironment::HandleInput(Mouse::mx, Mouse::my, Mouse::IsLeftDown(), false, kb);
        }
    }

    {
        int notches = WaylandServer::PumpFinger(Mouse::mx, Mouse::my);   // two fingers on the pad
        Window* fw = notches ? WindowManager::GetFocusedWindow() : nullptr;
        if (fw && fw->input && !WaylandServer::IsWaylandWindow(fw->id)) { TaskMem::WindowScope _tms(fw->id); fw->input(fw, 3, notches, 0); }
    }
    if (scroll_delta != 0) {
        // scroll targets the surface under the pointer, which avoids a stale focus when
        // firefox owns two windows during a subsurface move.
        WaylandServer::ForwardWheelSteps(Mouse::mx, Mouse::my, scroll_delta);   // flips to the wl axis sign
        Window* fw = WindowManager::GetFocusedWindow();
        if (fw && fw->input && !WaylandServer::IsWaylandWindow(fw->id))
            { TaskMem::WindowScope _tms(fw->id); fw->input(fw, 3, scroll_delta, 0); }
    }

    }

    // the NetworkProcess is starved the same way as the gui loop once firefox
    // owns the bsp; drain the nic here too so packet rx keeps a ~16ms latency.
    LinuxNetBridge::PumpTick();
    // the gui loop is starved while firefox owns the bsp, so the stall
    // diagnostic ring is dumped from here too (it paces itself to 20s).
    ff_main_ring_dump();
    DesktopEnvironment::Update();
    // damage-gated like the gui loop. This pump runs inside the syscalls of whatever is on the bsp
    // (firefox, once it is up) with kls_lock held, so a frame drawn here costs that app time. Draw
    // only on damage, on a requested frame deadline or during a live animation or drag. Otherwise
    // run a slow fallback (clock), spaced at 8x the last pumped frame's cost and at least 1s.
    if (g_pump_modal || Graphics::ShouldRender()) {
        static uint32_t s_pump_cost_ms = 0, s_pump_last_ms = 0;
        uint32_t t = Timer::GetRealMs();
        bool want = Graphics::ConsumeUIDirty();
        if (Graphics::ConsumeFrameDue(t)) want = true;
        if (WindowManager::HasActiveAnimations() || WindowManager::IsDragging()) want = true;
        if (KSA::ModalActive()) want = true;   // hover/typed echo, fallback or not
        if (KCast::PickerActive()) want = true;   // screen sharing picker frames
        if (SetupScreen::WantsFrame()) want = true;   // the setup's scene plays
        static int s_pump_mx = -1, s_pump_my = -1;   // the cursor is drawn per frame
        if (Mouse::mx != s_pump_mx || Mouse::my != s_pump_my) {
            // the hardware cursor plane moves without a frame when the intel
            // accel stage owns it (kurono.igpu.accel=1).
            if (!IntelAccel::CursorUpdate(Mouse::mx, Mouse::my)) {
                want = true;
                // software cursor: repaint under the old and new footprint.
                if (s_pump_mx >= 0) Mouse::DamageCursor(s_pump_mx, s_pump_my);
                Mouse::DamageCursor(Mouse::mx, Mouse::my);
            }
            s_pump_mx = Mouse::mx; s_pump_my = Mouse::my;
        }
        uint32_t fb = s_pump_cost_ms * 8 > 1000u ? s_pump_cost_ms * 8 : 1000u;
        // the gui loop renders under g_fb_lock and can be mid-frame when its heartbeat
        // looks stale. under kurono.sched=2 this pump skips the frame while that lock is held.
        bool may_draw = Graphics::PumpEnter();
        if (may_draw && (want || (uint32_t)(t - s_pump_last_ms) >= fb)) {
            s_pump_last_ms = t;
            // the same damage scissor passes as the gui loop (kurono.gfx.scissor=1)
            const bool ksa_hold = KSA::ModalActive() && KSA::ModalBackdropReady();
            if (ksa_hold) {
                // the new look's modal holds its dimmed backdrop; no desktop repaint
            } else if (SetupScreen::Active())
                SetupScreen::Render();   // the setup draws the whole frame
            else if (Graphics::ScissorEnabled() && !BootAnim::Active() && !BootAnim::CoversScreen() && !KSA::ModalActive() && !CameraPrompt::QuestionActive() && !LockScreen::EntryActive() && !KCast::PickerActive())
                DesktopEnvironment::RenderScissored();
            else
                DesktopEnvironment::Render();
            if (KSA::ModalActive()) KSA::RenderPromptOverlay();   // modal over the live desktop
            LockScreen::EntryComposite();   // the desktop rising out of the lock screen
            KCast::RenderOverlay();   // sharing picker and stop mark, above the scene
            Mouse::DrawAt(Mouse::mx, Mouse::my);
            BootAnim::Composite();   // boot animation overlay, no-op when done
            Graphics::SwapBuffers();
            s_pump_cost_ms = Timer::GetRealMs() - t;
        } else if (!may_draw && want) {
            Graphics::MarkUIDirty();   // the gui loop draws it instead
        }
        // land page flips the slower pipe deferred (kurono.igpu.flip=1); this
        // pump is the only compositor that runs while an app owns the bsp.
        if (may_draw && IntelAccel::FlipBusy()) IntelAccel::FlipService();
        Graphics::PumpLeave();
    }

    reentrant = false;
}

void KuronoShell::PumpModalUI() {
    g_pump_modal = true;
    PumpUI();
    g_pump_modal = false;
}

static int pipe_split(const char* s, int from);

int KuronoShell::Execute(const char* cmdline, char* output, int max_output) {
    if (!cmdline || !cmdline[0]) return 0;
    output[0] = 0;

    ClearCommandCancel();
    g_shell_incremental_used = false;

    // a pipe segment is not a typed line: no history, no selector
    const bool piping = pipe_cur() != nullptr;
    // a line that can hold a wi-fi password is not kept
    const bool secret = sstart(cmdline, "wifi connect ") || (sstart(cmdline, "nmcli ") && shas(cmdline, " password "));
    if (!piping && !secret) AddHistory(cmdline);

    // if there's a pending conflict, check if the user typed a number to resolve it
    if (conflict_pending && !piping) {
        int choice = 0;
        if (cmdline[0] >= '1' && cmdline[0] <= '9' && (cmdline[1] == 0 || cmdline[1] == ' ')) {
            choice = cmdline[0] - '0';
        }
        if (choice >= 1 && choice <= conflict_count) {
            return ResolveConflict(choice, output, max_output);
        }
        // not a valid selection -- cancel conflict and process as normal command
        conflict_pending = false;
    }

    // variable expansion
    char expanded[SHELL_MAX_CMD];
    ExpandVars(cmdline, expanded, SHELL_MAX_CMD);

    // check for pipes
    if (pipe_split(expanded, 0) >= 0) return ExecutePiped(expanded, output, max_output);

    // check for cross-env prefix: "linux:cmd" or "windows:cmd"
    const char* actual_cmd = expanded;
    CmdEnvironment saved_env = current_env;
    bool temp_env = false;

    if (sstart(expanded, "linux:")) {
        current_env = ENV_LINUX; actual_cmd = expanded + 6; temp_env = true;
    } else if (sstart(expanded, "windows:")) {
        current_env = ENV_WINDOWS; actual_cmd = expanded + 8; temp_env = true;
    } else if (sstart(expanded, "kurono:")) {
        current_env = ENV_KURONO; actual_cmd = expanded + 7; temp_env = true;
    } else if (sstart(expanded, "debian:")) {
        current_env = ENV_DEBIAN; actual_cmd = expanded + 7; temp_env = true;
    }

    // parse args
    const char* argv[SHELL_MAX_ARGS];
    char words[SHELL_MAX_CMD];
    int argc = ParseArgs(actual_cmd, argv, SHELL_MAX_ARGS, words);
    if (argc < 0) {
        if (temp_env) current_env = saved_env;
        sappend(output, 0, max_output, "the command is too long for the Kurono shell\n");
        return 1;
    }
    if (argc == 0) {    
        if (temp_env) current_env = saved_env;
        return 0;
    }

    // pings all execution backends: registered commands, alpine vm, powershell
    if (!temp_env) {
        ShellCommand* matches[4];
        int match_count = FindAllCommands(argv[0], matches, 4);

        // separate registered non-auto matches
        int reg_count = 0;
        ShellCommand* reg_matches[4];
        for (int i = 0; i < match_count; i++) {
            if (matches[i]->env != ENV_AUTO)
                reg_matches[reg_count++] = matches[i];
        }

        // build combined option list from all os backends
        int total = 0;
        for (int i = 0; i < reg_count && total < 8; i++) {
            conflict_choices[total] = reg_matches[i];
            conflict_backend[total] = CB_REGISTERED;
            total++;
        }

        // dynamic probe: ping alpine vm + powershell at kernel level
        // probe when: 2+ registered conflicts (extend menu) or 0 registered & no auto (fallback)
        bool has_auto = (match_count > reg_count);
        bool do_probe = (reg_count >= 2) || (reg_count == 0 && !has_auto);

        if (do_probe) {
            if (ProbeAlpine(argv[0]) && total < 8) {
                conflict_choices[total] = nullptr;
                conflict_backend[total] = CB_ALPINE;
                total++;
            }
            if (ProbePwsh(argv[0]) && total < 8) {
                conflict_choices[total] = nullptr;
                conflict_backend[total] = CB_PWSH;
                total++;
            }
        }

        if (total > 1 && !(piping && reg_count > 0)) {
            // more than one os backend has this command, so show a selector.
            conflict_pending = true;
            conflict_count = total;
            scpy(conflict_cmdline, actual_cmd, SHELL_MAX_CMD);

            int p = 0;
            p = sappend(output, p, max_output, "\033[33m[Conflict] '");
            p = sappend(output, p, max_output, argv[0]);
            p = sappend(output, p, max_output, "' found across multiple OS backends:\033[0m\n");
            for (int i = 0; i < total; i++) {
                p = sappend(output, p, max_output, "  ");
                p = sappend_char(output, p, max_output, '1' + i);
                p = sappend(output, p, max_output, ")  ");
                if (conflict_backend[i] == CB_REGISTERED) {
                    p = sappend(output, p, max_output, EnvName(conflict_choices[i]->env));
                    p = sappend(output, p, max_output, ":");
                    p = sappend(output, p, max_output, conflict_choices[i]->name);
                    p = sappend(output, p, max_output, "  -- ");
                    p = sappend(output, p, max_output, conflict_choices[i]->description);
                } else if (conflict_backend[i] == CB_ALPINE) {
                    p = sappend(output, p, max_output, "\033[32mAlpine VM\033[0m");
                    p = sappend(output, p, max_output, "  -- Run in Alpine Linux guest");
                } else if (conflict_backend[i] == CB_PWSH) {
                    p = sappend(output, p, max_output, "\033[36mPowerShell\033[0m");
                    p = sappend(output, p, max_output, "  -- Run via pwsh in Alpine");
                }
                p = sappend_char(output, p, max_output, '\n');
            }
            p = sappend(output, p, max_output, "Select (1-");
            p = sappend_char(output, p, max_output, '0' + total);
            p = sappend(output, p, max_output, "): ");
            if (temp_env) current_env = saved_env;
            return p;
        }

        // a single match that is dynamic only (no registered command) runs directly.
        if (total == 1 && reg_count == 0) {
            int r = 0;
            if (conflict_backend[0] == CB_ALPINE)
                r = RunViaAlpine(actual_cmd, output, max_output);
            else if (conflict_backend[0] == CB_PWSH)
                r = RunViaPwsh(actual_cmd, output, max_output);
            ConduitBridge::RecordCommand(actual_cmd);
            if (temp_env) current_env = saved_env;
            return r;
        }
    }

    // find and execute command -- silently uses current env match first
    ShellCommand* cmd = FindCommand(argv[0]);

    int result = 0;
    if (cmd && cmd->handler) {
        static KuronoShell shell_singleton;
        result = cmd->handler(&shell_singleton, argc, argv, output, max_output);
    } else {
        // check if it's a kcl script - run it through the kcl interpreter.
        // resolve a bare name against the cwd if it isn't already a path.
        int nlen = slen(argv[0]);
        if (nlen > 4 && argv[0][nlen-4] == '.' && argv[0][nlen-3] == 'k' &&
            argv[0][nlen-2] == 'c' && argv[0][nlen-1] == 'l') {
            if (KVFS::Exists(argv[0])) {
                result = KCL::ExecFile(argv[0], output, max_output);
            } else {
                PathBuf path;
                const char* cwd = KVFS::GetCwd();
                int pi = 0;
                for (int i = 0; cwd && cwd[i] && pi < KVFS_MAX_PATH - 1; i++) path[pi++] = cwd[i];
                if (pi == 0 || path[pi-1] != '/') { if (pi < KVFS_MAX_PATH - 1) path[pi++] = '/'; }
                for (int i = 0; argv[0][i] && pi < KVFS_MAX_PATH - 1; i++) path[pi++] = argv[0][i];
                path[pi] = 0;
                result = KCL::ExecFile(path, output, max_output);
            }
        } else {
            result = sappend(output, 0, max_output, "ksh: command not found: ");
            result = sappend(output, result, max_output, argv[0]);
            result = sappend_char(output, result, max_output, '\n');
        }
    }

    ConduitBridge::RecordCommand(actual_cmd);

    if (temp_env) current_env = saved_env;
    return result;
}

// index of the next '|' outside quotes from `from`, else -1. a quote opens only
// at the start of a word, the same rule as ParseArgs
static int pipe_split(const char* s, int from) {
    char quote = 0;
    bool word_start = true;
    for (int i = from; s[i]; i++) {
        char c = s[i];
        if (quote) { if (c == quote) { quote = 0; word_start = false; } continue; }
        if (c == '|') return i;
        if (word_start && (c == '"' || c == '\'')) quote = c;
        word_start = (c == ' ' || c == '\t');
    }
    return -1;
}

static const int PIPE_BUF_BYTES = 64 * 1024;

int KuronoShell::ExecutePiped(const char* cmdline, char* output, int max_output) {
    if (!output || max_output <= 0) return 0;
    output[0] = 0;

    // refuse an empty stage before anything runs
    for (int from = 0;;) {
        int bar = pipe_split(cmdline, from);
        int end = bar < 0 ? slen(cmdline) : bar;
        int i = from;
        while (i < end && (cmdline[i] == ' ' || cmdline[i] == '\t')) i++;
        if (i == end) {
            SetExitStatus(2);
            const bool oror = from > 0 && cmdline[from] == '|';
            return sappend(output, 0, max_output, oror ? "ksh: '||' is not supported\n"
                                                       : "ksh: syntax error near '|'\n");
        }
        if (bar < 0) break;
        from = bar + 1;
    }

    char* mem = (char*)KernelHeap::Alloc(2 * PIPE_BUF_BYTES + SHELL_MAX_CMD);
    PipeSlot* slot = pipe_cur();
    const bool nested = slot != nullptr;
    if (!slot && mem) slot = pipe_claim();
    if (!mem || !slot) {
        if (mem) KernelHeap::Free(mem);
        SetExitStatus(1);
        return sappend(output, 0, max_output, mem ? "ksh: too many pipelines at once\n" : "ksh: out of memory for a pipe\n");
    }
    const PipeSlot saved = *slot;
    char* bufs[2] = { mem, mem + PIPE_BUF_BYTES };
    char* seg = mem + 2 * PIPE_BUF_BYTES;

    int len = 0, n = 0;
    bool cut = false, last = false;
    const char* result = bufs[0];
    for (int from = 0; !last; n++) {
        int bar = pipe_split(cmdline, from);
        last = bar < 0;
        int end = last ? slen(cmdline) : bar;
        int si = 0;
        while (cmdline[from] == ' ') from++;
        for (int i = from; i < end && si < SHELL_MAX_CMD - 1; i++) seg[si++] = cmdline[i];
        seg[si] = 0;
        from = bar + 1;

        char* out_buf = bufs[n & 1];
        for (int i = 0; i < PIPE_BUF_BYTES; i++) out_buf[i] = 0;
        slot->data = n ? bufs[(n - 1) & 1] : saved.data;
        slot->len = n ? len : saved.len;
        slot->quiet = !last || saved.quiet;
        Execute(seg, out_buf, PIPE_BUF_BYTES);
        out_buf[PIPE_BUF_BYTES - 1] = 0;
        len = slen(out_buf);
        result = out_buf;
        if (len >= PIPE_BUF_BYTES - 16) cut = true;
        // the status of a pipeline is the last command's
        if (!last) TakeExitStatus();
        if (!last && IsCommandCancelRequested()) break;
    }
    if (nested) *slot = saved;
    else slot->who = nullptr;

    int p = 0;
    static const char note[] = "\n[pipe: output cut]\n";
    const bool clipped = len >= max_output;
    const int room = (cut || clipped) ? max_output - (int)sizeof(note) : max_output - 1;
    while (p < len && p < room) { output[p] = result[p]; p++; }
    if (p >= 0 && p < max_output) output[p] = 0;
    if (cut || clipped) p = sappend(output, p, max_output, note);
    KernelHeap::Free(mem);
    return p;
}

int KuronoShell::ExecuteCrossEnv(const char* cmdline, char* output, int max_output) {
    return Execute(cmdline, output, max_output);
}

void KuronoShell::GetPrompt(char* buf, int max_len) {
    int p = 0;
    const char* user = GetVar("USER");
    const char* host = GetVar("HOSTNAME");
    const char* cwd = KVFS::GetCwd();
    const char* ps1 = GetVar("PS1");

    if (!user) user = "user";
    if (!host) host = "kurono";
    if (!cwd) cwd = "/";

    // windows environment uses its own ps1 style
    if (current_env == ENV_WINDOWS) {
        if (ps1 && ps1[0]) {
            p = sappend(buf, p, max_len, ps1);
        } else {
            p = sappend(buf, p, max_len, "C:\\> ");
        }
        return;
    }

    // linux & kurono environments: interpret ps1 escape sequences
    // supported: \u (user), \h (host), \w (cwd with ~ abbrev), \$ ($ or #)
    if (ps1 && ps1[0]) {
        const char* home = GetVar("HOME");
        for (int i = 0; ps1[i] && p < max_len - 1; i++) {
            if (ps1[i] == '\\' && ps1[i+1]) {
                i++;
                switch (ps1[i]) {
                    case 'u': p = sappend(buf, p, max_len, user); break;
                    case 'h': p = sappend(buf, p, max_len, host); break;
                    case 'w':
                        if (home && sstart(cwd, home)) {
                            p = sappend_char(buf, p, max_len, '~');
                            p = sappend(buf, p, max_len, cwd + slen(home));
                        } else {
                            p = sappend(buf, p, max_len, cwd);
                        }
                        break;
                    case '$': p = sappend_char(buf, p, max_len, '$'); break;
                    case 'n': p = sappend_char(buf, p, max_len, '\n'); break;
                    default:  p = sappend_char(buf, p, max_len, ps1[i]); break;
                }
            } else {
                p = sappend_char(buf, p, max_len, ps1[i]);
            }
        }
    } else {
        // default fallback: user@host:cwd$
        p = sappend(buf, p, max_len, user);
        p = sappend_char(buf, p, max_len, '@');
        p = sappend(buf, p, max_len, host);
        p = sappend_char(buf, p, max_len, ':');
        const char* home = GetVar("HOME");
        if (home && sstart(cwd, home)) {
            p = sappend_char(buf, p, max_len, '~');
            p = sappend(buf, p, max_len, cwd + slen(home));
        } else {
            p = sappend(buf, p, max_len, cwd);
        }
        p = sappend(buf, p, max_len, "$ ");
    }
}

//  dynamic os probing - kernel-level backend detection

// known powershell commands/aliases for fast probe (no vm call needed)
static const char* pwsh_known[] = {
    "whoami", "hostname", "ls", "cat", "pwd", "date", "echo", "mkdir", "rm",
    "cp", "mv", "ps", "kill", "clear", "sort", "man", "cd", "dir", "type",
    "del", "copy", "move", "ren", "find", "select", "where", "foreach",
    "write", "read", "set", "get", "new", "remove", "start", "stop",
    "test", "measure", "compare", "format", "out", "export", "import",
    "invoke", "ping", "curl", "wget", "head", "tail", "wc", "grep",
    "uname", "uptime", "id", "chmod", "chown", "df", "du", "mount",
    nullptr
};

// cache alpine's available commands (fetched from vm once per boot)
void KuronoShell::CacheAlpineCommands() {
    if (alpine_cmd_cached) return;
    if (!Hypervisor::IsLinuxGuestEnabled() || Hypervisor::GetLinuxGuestProfile() != LINUX_GUEST_ALPINE) return;
    if (!Hypervisor::IsAlpineBooted()) return;
    if (Hypervisor::GetStats().total_exits == 0) return;

    char result[4096];
    result[0] = 0;
    // busybox provides most commands; also scan /usr/bin
    int n = Hypervisor::AlpineExec(
        "busybox --list 2>/dev/null; ls /usr/bin /usr/sbin 2>/dev/null",
        result, (int)sizeof(result) - 1);
    if (n > 0) {
        result[n] = 0;
        // convert newlines to spaces for easy word search
        for (int i = 0; i < n; i++) {
            if (result[i] == '\n' || result[i] == '\r') result[i] = ' ';
        }
        scpy(alpine_cmd_cache, result, 4096);
        alpine_cmd_cached = true;
    }
}

// check if a command exists in alpine vm (cached word search)
bool KuronoShell::ProbeAlpine(const char* cmd_name) {
    if (!Hypervisor::IsLinuxGuestEnabled() || Hypervisor::GetLinuxGuestProfile() != LINUX_GUEST_ALPINE)
        return false;
    if (!Hypervisor::IsAlpineBooted()) return false;
    if (!alpine_cmd_cached) CacheAlpineCommands();
    if (!alpine_cmd_cached) return false;

    int cmd_len = 0;
    while (cmd_name[cmd_len]) cmd_len++;
    if (cmd_len == 0 || cmd_len > 63) return false;

    // word-boundary search in the cached space-separated list
    const char* p = alpine_cmd_cache;
    while (*p) {
        // skip spaces
        while (*p == ' ') p++;
        if (!*p) break;
        // compare word
        const char* start = p;
        int wlen = 0;
        while (*p && *p != ' ') { p++; wlen++; }
        if (wlen == cmd_len) {
            bool match = true;
            for (int i = 0; i < cmd_len; i++) {
                if (start[i] != cmd_name[i]) { match = false; break; }
            }
            if (match) return true;
        }
    }
    return false;
}

// check if a command is a known powershell cmdlet/alias
bool KuronoShell::ProbePwsh(const char* cmd_name) {
    if (!pwsh_available) return false;
    for (int i = 0; pwsh_known[i]; i++) {
        if (seq(cmd_name, pwsh_known[i])) return true;
    }
    // also check cmdlet pattern: verb-noun (contains '-')
    for (const char* c = cmd_name; *c; c++) {
        if (*c == '-') return true;
    }
    return false;
}

// execute a command in the alpine vm guest
int KuronoShell::RunViaAlpine(const char* cmdline, char* output, int max_output) {
    if (!Hypervisor::IsLinuxGuestEnabled()) {
        return sappend(output, 0, max_output,
            "\033[31m[Alpine] Linux guest integration is disabled in Settings > System > Linux.\033[0m\n");
    }
    if (Hypervisor::GetLinuxGuestProfile() != LINUX_GUEST_ALPINE) {
        return sappend(output, 0, max_output,
            "\033[31m[Alpine] Alpine is not the selected guest profile. Switch it in Settings > System > Linux.\033[0m\n");
    }
    if (!Hypervisor::IsAlpineBooted()) {
        return sappend(output, 0, max_output,
            "\033[31m[Alpine] VM not booted. Run 'alpine boot' first.\033[0m\n");
    }
    char result[4096];
    int n = Hypervisor::AlpineExec(cmdline, result, (int)sizeof(result) - 1);
    if (n <= 0) {
        int p = 0;
        p = sappend(output, p, max_output, "\033[32m[Alpine]\033[0m ");
        p = sappend(output, p, max_output, "(no output)\n");
        return p;
    }
    result[n] = 0;
    int p = 0;
    p = sappend(output, p, max_output, "\033[32m[Alpine]\033[0m ");
    p = sappend(output, p, max_output, result);
    if (n > 0 && result[n-1] != '\n')
        p = sappend_char(output, p, max_output, '\n');
    return p;
}

// execute a command via powershell (pwsh in alpine vm)
int KuronoShell::RunViaPwsh(const char* cmdline, char* output, int max_output) {
    if (!Hypervisor::IsLinuxGuestEnabled() || Hypervisor::GetLinuxGuestProfile() != LINUX_GUEST_ALPINE) {
        return sappend(output, 0, max_output,
            "\033[31m[PowerShell] PowerShell bridge currently requires the Alpine guest profile.\033[0m\n");
    }
    if (!pwsh_available) {
        return sappend(output, 0, max_output,
            "\033[31m[PowerShell] Not installed. Run 'pwsh-setup' first.\033[0m\n");
    }
    // build: pwsh -noprofile -c "cmdline"
    char pwsh_cmd[512];
    scpy(pwsh_cmd, "pwsh -NoProfile -c \"", 512);
    scat(pwsh_cmd, cmdline, 500);
    scat(pwsh_cmd, "\"", 512);

    char result[4096];
    int n = Hypervisor::AlpineExec(pwsh_cmd, result, (int)sizeof(result) - 1);
    if (n <= 0) {
        int p = 0;
        p = sappend(output, p, max_output, "\033[36m[PowerShell]\033[0m ");
        p = sappend(output, p, max_output, "(no output)\n");
        return p;
    }
    result[n] = 0;
    int p = 0;
    p = sappend(output, p, max_output, "\033[36m[PowerShell]\033[0m ");
    p = sappend(output, p, max_output, result);
    if (n > 0 && result[n-1] != '\n')
        p = sappend_char(output, p, max_output, '\n');
    return p;
}

// recovery toolbox command names (see cmd_rtool)
static const char* const RTOOL_NAMES[] = {
    "ntfsfix", "ntfsinfo", "ntfsls", "ntfscat", "ntfsclone", "ntfsundelete",
    "ntfsresize", "ntfslabel", "ntfscluster", "ntfscmp", "mkntfs",
    "e2fsck", "debugfs", "dumpe2fs", "tune2fs", "resize2fs",
    "fsck.fat", "fatlabel", "testdisk", "photorec", "chntpw", "reged",
    "busybox", nullptr
};

namespace ShellBuiltins {
    int cmd_crash(KuronoShell*, int, const char**, char*, int);
    int cmd_kguard(KuronoShell*, int, const char**, char*, int);
    int cmd_hacked(KuronoShell*, int, const char**, char*, int);
    int cmd_gpu(KuronoShell*, int, const char**, char*, int);
    int cmd_gpuprobe(KuronoShell*, int, const char**, char*, int);
    int cmd_gpuaux(KuronoShell*, int, const char**, char*, int);
    int cmd_gpumode(KuronoShell*, int, const char**, char*, int);
    int cmd_hyper(KuronoShell*, int, const char**, char*, int);
    int cmd_gpuaccel(KuronoShell*, int, const char**, char*, int);
    int cmd_gfxbench(KuronoShell*, int, const char**, char*, int);
    int cmd_gfxtrace(KuronoShell*, int, const char**, char*, int);
    int cmd_display(KuronoShell*, int, const char**, char*, int);
    int cmd_kurono(KuronoShell*, int, const char**, char*, int);
    int cmd_memboot(KuronoShell*, int, const char**, char*, int);
    int cmd_screenshot(KuronoShell*, int, const char**, char*, int);
    int cmd_cpufreq(KuronoShell*, int, const char**, char*, int);
    int cmd_poweroff(KuronoShell*, int, const char**, char*, int);
    int cmd_suspend(KuronoShell*, int, const char**, char*, int);
    int cmd_ffmpeg(KuronoShell*, int, const char**, char*, int);
    int cmd_rtool(KuronoShell*, int, const char**, char*, int);
    int cmd_recovery(KuronoShell*, int, const char**, char*, int);
    int cmd_audio(KuronoShell*, int, const char**, char*, int);
    int cmd_wltest(KuronoShell*, int, const char**, char*, int);
    int cmd_kapp(KuronoShell*, int, const char**, char*, int);   // kui/kui_launch.cpp
    int cmd_pthtest(KuronoShell*, int, const char**, char*, int);
    int cmd_mmapreuse(KuronoShell*, int, const char**, char*, int);
    int cmd_mmapholetest(KuronoShell*, int, const char**, char*, int);
    int cmd_sleeptest(KuronoShell*, int, const char**, char*, int);
    int cmd_sigtest(KuronoShell*, int, const char**, char*, int);
    int cmd_settings_open(KuronoShell*, int, const char**, char*, int);
    int cmd_kscreen(KuronoShell*, int, const char**, char*, int);
    int cmd_errscreen(KuronoShell*, int, const char**, char*, int);
    int cmd_kslot(KuronoShell*, int, const char**, char*, int);
    int cmd_kos(KuronoShell*, int, const char**, char*, int);
    int cmd_open(KuronoShell*, int, const char**, char*, int);
    int cmd_fdtest(KuronoShell*, int, const char**, char*, int);
    int cmd_playvideo(KuronoShell*, int, const char**, char*, int);
    int cmd_persisttest(KuronoShell*, int, const char**, char*, int);
    int cmd_ken(KuronoShell*, int, const char**, char*, int);
    int cmd_firefox(KuronoShell*, int, const char**, char*, int);
    int cmd_claude(KuronoShell*, int, const char**, char*, int);
    int cmd_opencode(KuronoShell*, int, const char**, char*, int);
}

void KuronoShell::RegisterBuiltins() {
    using namespace ShellBuiltins;
    RegisterCommand("help",     "Show available commands",     ENV_KURONO, "builtin", cmd_help);
    RegisterCommand("denji",    "Open Denji video player",     ENV_KURONO, "media",   cmd_denji);
    RegisterCommand("ffmpeg",   "Run embedded ffmpeg transcoder", ENV_AUTO, "media",   cmd_ffmpeg);
    RegisterCommand("recovery", "Rescue entry point: drives, toolbox, ai", ENV_AUTO, "recovery", cmd_recovery);
    RegisterCommand("audio",    "Audio status / restart / stop / test tone", ENV_AUTO, "system", cmd_audio);
    for (int i = 0; RTOOL_NAMES[i]; i++)
        RegisterCommand(RTOOL_NAMES[i], "Recovery toolbox (static linux binary)", ENV_AUTO, "recovery", cmd_rtool);
    RegisterCommand("wltest",   "Run the wl_shm wayland render test", ENV_AUTO, "media", cmd_wltest);
    RegisterCommand("kapp",     "Run a ring-3 kui app from /system/apps", ENV_AUTO, "media", cmd_kapp);
    RegisterCommand("xdg-open", "Open a file or link with the right program", ENV_AUTO, "system", cmd_open);
    RegisterCommand("open",     "Open a file or link with the right program", ENV_AUTO, "system", cmd_open);
    RegisterCommand("kos",      "Control the system from a shell: kos help", ENV_AUTO, "system", cmd_kos);
    RegisterCommand("pthtest",  "Run the pthreads (clone+futex) smoke test", ENV_AUTO, "media", cmd_pthtest);
    RegisterCommand("mmapreuse","Run the mmap hole reuse tests (t1|t2|t3|all)", ENV_AUTO, "system", cmd_mmapreuse);
    RegisterCommand("mmapholetest","Run the mmap hole cache self-test", ENV_AUTO, "system", cmd_mmapholetest);
    RegisterCommand("sleeptest","Run the interruptible-sleep timing/signal test", ENV_AUTO, "system", cmd_sleeptest);
    RegisterCommand("sigtest",  "Run the signal delivery + sigaltstack test", ENV_AUTO, "system", cmd_sigtest);
    RegisterCommand("settings", "Open Settings, optionally on a page (settings network)", ENV_AUTO, "system", cmd_settings_open);
    RegisterCommand("kscreen",  "Draw an error screen preview: kscreen blue|choices|red", ENV_AUTO, "system", cmd_kscreen);
    RegisterCommand("errscreen","Inject a driver failure: errscreen display|second|wifi|disk|iommu ok|ok2|fail", ENV_AUTO, "system", cmd_errscreen);
    RegisterCommand("kslot",    "Kurono versions: kslot status|stage <file>|previous|recovery", ENV_AUTO, "system", cmd_kslot);
    RegisterCommand("fdtest",   "Run the close-on-exec + unix socket table test", ENV_AUTO, "system", cmd_fdtest);
    RegisterCommand("firefox",  "Launch Firefox (installs it first if needed)", ENV_AUTO, "apps", cmd_firefox);
    RegisterCommand("claude",   "Run Claude Code (loads the CLAUDE file from the KURONO partition)", ENV_AUTO, "apps", cmd_claude);
    RegisterCommand("opencode", "Run OpenCode (loads the OPENCODE file from the KURONO partition)", ENV_AUTO, "apps", cmd_opencode);
    RegisterCommand("persisttest","Test kvfs persistence across reboot", ENV_AUTO, "system", cmd_persisttest);
    RegisterCommand("playvideo","Play the imported video (ssstik)", ENV_AUTO, "media",  cmd_playvideo);
    RegisterCommand("vgpu",     "VirtIO-GPU host status",      ENV_KURONO, "virt",    cmd_vgpu);
    RegisterCommand("version",  "Show OS version",             ENV_KURONO, "builtin", cmd_version);
    RegisterCommand("env",      "Show current environment",    ENV_KURONO, "builtin", cmd_env);
    RegisterCommand("switch",   "Switch environment",          ENV_KURONO, "builtin", cmd_switch);
    RegisterCommand("clear",    "Clear terminal",              ENV_KURONO, "builtin", cmd_clear);
    RegisterCommand("echo",     "Print text",                  ENV_KURONO, "builtin", cmd_echo);
    RegisterCommand("set",      "Set variable",                ENV_KURONO, "builtin", cmd_set);
    RegisterCommand("export",   "Set variable (NAME=value)",   ENV_AUTO,   "builtin", cmd_set);
    RegisterCommand("alias",    "Set command alias",           ENV_KURONO, "builtin", cmd_alias);
    RegisterCommand("history",  "Show command history",        ENV_KURONO, "builtin", cmd_history);
    RegisterCommand("exit",     "Exit shell",                  ENV_KURONO, "builtin", cmd_exit);
    RegisterCommand("reboot",   "Reboot system",               ENV_KURONO, "builtin", cmd_reboot);
    RegisterCommand("shutdown", "Shutdown system",              ENV_KURONO, "builtin", cmd_shutdown);
    RegisterCommand("restart",  "Restart shell",                ENV_KURONO, "builtin", cmd_restart);
    RegisterCommand("crash",    "Trigger kernel panic test",  ENV_KURONO, "system",  cmd_crash);
    RegisterCommand("kguard",   "Kernel self tests that disturb", ENV_KURONO, "system", cmd_kguard);
    RegisterCommand("hacked",   "Drill: Kurono thinks someone broke in (bend, door, shelter, pool)", ENV_KURONO, "system", cmd_hacked);
    RegisterCommand("gpu",      "Show GPU information",        ENV_KURONO, "system",  cmd_gpu);
    RegisterCommand("gpuprobe", "Read-only Intel display register report", ENV_AUTO, "system", cmd_gpuprobe);
    RegisterCommand("gpuaux",   "Intel DP AUX report: DPCD + EDID of attached sinks", ENV_AUTO, "system", cmd_gpuaux);
    RegisterCommand("hyper",    "The hypervisor below Kurono: status | word", ENV_AUTO, "system", cmd_hyper);
    RegisterCommand("gpumode",  "Intel external DP on pipe B: status | light [hz] | rate HZ | off", ENV_AUTO, "system", cmd_gpumode);
    RegisterCommand("gpuaccel", "Intel display acceleration: status | on | off | test", ENV_AUTO, "system", cmd_gpuaccel);
    RegisterCommand("gfxbench", "compositor cursor/drag benchmark: run | last | scissor on|off", ENV_AUTO, "system", cmd_gfxbench);
    RegisterCommand("gfxtrace", "last frames + histogram from the kurono.gfxtrace ring", ENV_AUTO, "system", cmd_gfxtrace);
    RegisterCommand("display",  "List / arrange display outputs", ENV_KURONO, "system",  cmd_display);
    RegisterCommand("sysinfo",  "System information",           ENV_KURONO, "builtin", cmd_sysinfo);

    // shell switch commands
    RegisterCommand("bash",      "Switch to Linux shell",        ENV_KURONO, "builtin", cmd_bash);
    RegisterCommand("linux",     "Switch to Linux environment",  ENV_KURONO, "builtin", cmd_bash);
    RegisterCommand("cmd",       "Switch to Windows shell",      ENV_KURONO, "builtin", cmd_cmd);

    // powershell - real pwsh via alpine vm
    RegisterCommand("pwsh-setup","Install PowerShell in Alpine", ENV_KURONO, "system",  cmd_pwsh_setup);
    RegisterCommand("pwsh",      "Run PowerShell command",       ENV_KURONO, "system",  cmd_pwsh);
    RegisterCommand("powershell","Run PowerShell command",       ENV_KURONO, "system",  cmd_pwsh);

    // common unix commands
    RegisterCommand("whoami",    "Print current user",           ENV_KURONO, "system",  cmd_whoami);
    RegisterCommand("uname",     "Print system information",     ENV_KURONO, "system",  cmd_uname);
    RegisterCommand("hostname",  "Print hostname",               ENV_KURONO, "system",  cmd_hostname);
    RegisterCommand("date",      "Print current date/time",      ENV_KURONO, "system",  cmd_date);
    RegisterCommand("uptime",    "Print system uptime",          ENV_KURONO, "system",  cmd_uptime);
    RegisterCommand("pwd",       "Print working directory",      ENV_KURONO, "filesystem",cmd_pwd);
    RegisterCommand("usermode",  "Run ring-3 demo process",      ENV_KURONO, "system",  cmd_usermode);

    // ksa and ken for hypervisor-backed privilege prompts and auth policy. amdo is the
    // command name; ken stays a hidden alias.
    RegisterCommand("amdo",     "Privilege & auth policy (KSA)", ENV_KURONO, "security", cmd_ken);
    RegisterCommand("ken",      "Hidden alias for amdo", ENV_KURONO, "security", cmd_ken);
    // sudo-style aliases: `sudo <command>` and the superseded `supr <command>`
    // run it through the ken approval gate. ENV_AUTO so the terminal's bridge
    // stubs exist. help hides both alias spellings.
    RegisterCommand("sudo",      "Run a command with administrator approval", ENV_AUTO, "security", cmd_ken);
    RegisterCommand("supr",      "Hidden alias for amdo", ENV_AUTO, "security", cmd_ken);

    // alpine vm bridge commands - embed alpine into shell
    RegisterCommand("alpine",   "Run command in Alpine VM",     ENV_KURONO, "system",  cmd_alpine);
    // ffmpeg registered above as the real embedded musl-static transcoder
    RegisterCommand("ffprobe",  "Media info (Alpine ffprobe)",  ENV_KURONO, "system",  cmd_ffprobe);
    RegisterCommand("apk",      "Alpine package manager",       ENV_KURONO, "package", cmd_apk);
    RegisterCommand("codecs",   "List registered codecs",       ENV_KURONO, "system",  cmd_codecs);

    // kurono system command - reload config, show info
    RegisterCommand("kurono",  "Kurono system control",        ENV_KURONO, "system",  cmd_kurono);
    RegisterCommand("memboot", "Boot-time ram census by subsystem", ENV_AUTO, "system", cmd_memboot);

    // screenshots, cpu frequency and power management commands.
    RegisterCommand("screenshot","Capture screen to a BMP",      ENV_KURONO, "system",  cmd_screenshot);
    RegisterCommand("cpufreq",  "Show per-core CPU frequency",   ENV_KURONO, "system",  cmd_cpufreq);
    RegisterCommand("poweroff", "Power off the machine",         ENV_KURONO, "system",  cmd_poweroff);
    RegisterCommand("suspend",  "Suspend to RAM (ACPI S3)",      ENV_KURONO, "system",  cmd_suspend);
}

//  built-in commands

namespace ShellBuiltins {

int cmd_help(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    int p = 0;
    p = Cli::Title(out, p, maxo, "Kurono", "every command, by kind");

    // group by category
    const char* cats[] = {"builtin", "filesystem", "text", "system", "network", "security", "package", "media", "linux", "virt", nullptr};
    const char* cat_names[] = {"Built-in", "Filesystem", "Text", "System", "Network", "Security", "Package", "Media", "Linux", "Virtual machines"};

    for (int ci = 0; cats[ci]; ci++) {
        bool has_any = false;
        for (int i = 0; i < sh->GetCommandCount(); i++) {
            ShellCommand* c = &sh->GetCommands()[i];
            // a name registered for two environments is one line
            bool seen = false;
            for (int j = 0; j < i && !seen; j++) seen = seq(sh->GetCommands()[j].name, c->name);
            if (!seen && seq(c->category, cats[ci]) && should_show_guest_command(c->name)) {
                if (!has_any) {
                    p = sappend(out, p, maxo, "  ");
                    p = Cli::Bold(out, p, maxo, cat_names[ci]);
                    p = sappend_char(out, p, maxo, '\n');
                    has_any = true;
                }
                p = sappend(out, p, maxo, "  ");
                p = Cli::Col(out, p, maxo, c->name, 15);
                p = sappend(out, p, maxo, c->description);
                p = sappend_char(out, p, maxo, '\n');
            }
        }
        if (has_any) p = sappend_char(out, p, maxo, '\n');
    }

    p = Cli::Note(out, p, maxo, "switch linux, switch windows and switch kurono change the command set");
    p = Cli::Note(out, p, maxo, "linux:ls runs one command from another set without switching");
    p = sappend_char(out, p, maxo, '\n');
    return p;
}

int cmd_version(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    return sappend(out, 0, maxo, "Kurono 0.7.9\n");
}

int cmd_denji(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    if (KuiKernel::LaunchRing3("denji"))   // ring 3 by default, the kernel build is the fallback
        return sappend(out, 0, maxo, "Opened the media player.\n");
    DenjiApp::Open();
    if (DenjiApp::IsOpen()) {
        return sappend(out, 0, maxo, "Opened Denji video player.\n");
    }
    return sappend(out, 0, maxo,
        "Denji video asset not embedded in this build.\n");
}

int cmd_vgpu(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    int p = 0;

    // sub-commands: passthrough <nvidia|amd>, reclaim, status (default)
    if (argc >= 2) {
        const char* sub = argv[1];
        if (sub && (sub[0]=='p' && sub[1]=='a')) { // passthrough
            const char* which = (argc >= 3) ? argv[2] : "";
            bool ok = false;
            if (which[0]=='n') ok = PCIPassthrough::HandoffNvidiaGPU();
            else if (which[0]=='a') ok = PCIPassthrough::HandoffAmdGPU();
            else return sappend(out, 0, maxo,
                                 "usage: vgpu passthrough <nvidia|amd>\n");
            return sappend(out, 0, maxo,
                            ok ? "passthrough engaged.\n"
                               : "passthrough failed (see serial log).\n");
        }
        if (sub && sub[0]=='r') { // reclaim
            const int before = PCIPassthrough::Count();
            if (!before) return sappend(out, 0, maxo, "no passthrough devices to reclaim.\n");
            PCIPassthrough::ReclaimAll();
            const int left = PCIPassthrough::Count();
            int rp = sappend(out, 0, maxo, "reclaimed ");
            rp = sappend_int(out, rp, maxo, before - left);
            rp = sappend(out, rp, maxo, " of ");
            rp = sappend_int(out, rp, maxo, before);
            rp = sappend(out, rp, maxo, " passthrough devices.\n");
            if (left) {
                KuronoShell::SetExitStatus(1);
                rp = sappend(out, rp, maxo, "the rest belong to a running guest.\n");
            }
            return rp;
        }
    }

    // status (default)
    p = sappend(out, p, maxo, "VirtIO-GPU host (path A: virtio scanout)\n");
    p = sappend(out, p, maxo, "  registered : ");
    p = sappend(out, p, maxo, VirtIOGPUHost::IsRegistered() ? "yes\n" : "no\n");
    p = sappend(out, p, maxo, "  vpci slots : ");
    p = sappend_int(out, p, maxo, VPCI::DeviceCount());
    p = sappend_char(out, p, maxo, '\n');
    p = sappend(out, p, maxo, "  resolution : ");
    p = sappend_int(out, p, maxo, VirtIOGPUHost::GetWidth());
    p = sappend(out, p, maxo, "x");
    p = sappend_int(out, p, maxo, VirtIOGPUHost::GetHeight());
    p = sappend_char(out, p, maxo, '\n');
    p = sappend(out, p, maxo, "  resources  : ");
    p = sappend_int(out, p, maxo, VirtIOGPUHost::ResourceCount());
    p = sappend_char(out, p, maxo, '\n');
    p = sappend(out, p, maxo, "  frames     : ");
    p = sappend_int(out, p, maxo, (int)VirtIOGPUHost::FrameCount());
    p = sappend_char(out, p, maxo, '\n');

    char buf[1024];
    PCIPassthrough::DumpStatus(buf, sizeof(buf));
    p = sappend(out, p, maxo, buf);
    return p;
}

int cmd_env(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    int p = 0;
    p = sappend(out, p, maxo, "Current environment: ");
    p = sappend(out, p, maxo, sh->EnvName(sh->GetEnv()));
    p = sappend_char(out, p, maxo, '\n');
    return p;
}

int cmd_switch(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    if (argc < 2) return sappend(out, 0, maxo, "Usage: switch linux|windows|kurono|debian\n");
    int p = 0;
    if (seq(argv[1], "linux")) {
        sh->SetEnv(ENV_LINUX);
        p = sappend(out, p, maxo, "Switched to Linux environment.\n");
    } else if (seq(argv[1], "windows")) {
        sh->SetEnv(ENV_WINDOWS);
        p = sappend(out, p, maxo, "Switched to Windows environment.\n");
    } else if (seq(argv[1], "kurono")) {
        sh->SetEnv(ENV_KURONO);
        p = sappend(out, p, maxo, "Switched to Kurono environment.\n");
    } else if (seq(argv[1], "debian")) {
        // Debian environment requires the rootfs to be installed via
        // `kpkg install debian` first.  If /debian/etc/os-release is
        // present we know the install completed.
        if (KVFS::Resolve("/debian/etc/os-release")) {
            sh->SetEnv(ENV_DEBIAN);
            p = sappend(out, p, maxo, "Switched to Debian environment.\n");
        } else {
            p = sappend(out, p, maxo, "Debian rootfs not installed. Run: kpkg install debian\n");
        }
    } else {
        p = sappend(out, p, maxo, "Unknown environment: ");
        p = sappend(out, p, maxo, argv[1]);
        p = sappend_char(out, p, maxo, '\n');
    }
    return p;
}

int cmd_clear(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    out[0] = '\x1b'; out[1] = '['; out[2] = 'C'; out[3] = 'L'; out[4] = 'R'; out[5] = 0;
    return 5;
}

int cmd_echo(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    int p = 0;
    for (int i = 1; i < argc; i++) {
        if (i > 1) p = sappend_char(out, p, maxo, ' ');
        // expand vars
        char expanded[256];
        sh->ExpandVars(argv[i], expanded, 256);
        p = sappend(out, p, maxo, expanded);
    }
    p = sappend_char(out, p, maxo, '\n');
    return p;
}

int cmd_set(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    if (argc < 2) {
        int p = 0;
        for (int i = 0; i < sh->var_count; i++) {
            p = sappend(out, p, maxo, sh->vars[i].key);
            p = sappend_char(out, p, maxo, '=');
            p = sappend(out, p, maxo, sh->vars[i].value);
            p = sappend_char(out, p, maxo, '\n');
        }
        return p;
    }
    // set key = value or set key=value
    if (argc >= 4 && seq(argv[2], "=")) {
        sh->SetVar(argv[1], argv[3]);
    } else if (argc >= 2) {
        // check for = in argv[1]
        char key[32]; int ki = 0;
        char val[128]; int vi = 0;
        bool found_eq = false;
        for (int i = 0; argv[1][i]; i++) {
            if (!found_eq && argv[1][i] == '=') { found_eq = true; continue; }
            if (!found_eq) { if (ki < 31) key[ki++] = argv[1][i]; }
            else { if (vi < 127) val[vi++] = argv[1][i]; }
        }
        key[ki] = 0; val[vi] = 0;
        if (found_eq) sh->SetVar(key, val);
    }
    return 0;
}

int cmd_alias(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    if (argc < 2) {
        int p = 0;
        for (int i = 0; i < sh->alias_count; i++) {
            p = sappend(out, p, maxo, "alias ");
            p = sappend(out, p, maxo, sh->aliases[i].name);
            p = sappend(out, p, maxo, "='");
            p = sappend(out, p, maxo, sh->aliases[i].value);
            p = sappend(out, p, maxo, "'\n");
        }
        return p;
    }
    if (argc >= 3) sh->SetAlias(argv[1], argv[2]);
    return 0;
}

int cmd_history(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    int p = 0;
    int count = sh->GetHistoryCount();
    int start = sh->history_count > SHELL_MAX_HIST ? sh->history_count - SHELL_MAX_HIST : 0;
    for (int i = start; i < sh->history_count && i < start + 50; i++) {
        p = sappend(out, p, maxo, "  ");
        p = sappend_int(out, p, maxo, i + 1);
        p = sappend(out, p, maxo, "  ");
        p = sappend(out, p, maxo, sh->GetHistory(i));
        p = sappend_char(out, p, maxo, '\n');
    }
    (void)count;
    return p;
}

int cmd_exit(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    return sappend(out, 0, maxo, "Goodbye.\n");
}

// a drill, not an attack: nothing is touched, the screen after a fault opens over the desktop
// and restore goes back to it (system/fault_screen.cpp)
int cmd_hacked(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    static const char* const places[4] = { "bend", "door", "shelter", "pool" };
    int place = -1;
    for (int i = 0; argc >= 2 && i < 4; i++) if (seq(argv[1], places[i])) place = i;
    if (argc >= 2 && place < 0) return sappend(out, 0, maxo, "hacked [bend|door|shelter|pool]\n");
    if (!FaultScreen::AskBreach(place)) return sappend(out, 0, maxo, "hacked: not now\n");
    int p = sappend(out, 0, maxo, "someone is inside.\n");
    p = sappend(out, p, maxo, "they are reading kernel memory.\n");
    return sappend(out, p, maxo, "shutting every door ...\n");
}

// kguard NAME: a self test that disturbs the running system (kernel/guard_test.cpp)
int cmd_kguard(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    const char* m = argc >= 2 ? GuardTest::Run(argv[1]) : nullptr;
    return sappend(out, 0, maxo, m ? m : "Usage: kguard diskclose|btlist|borrowed|rmtree\n");
}

int cmd_crash(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    // determine crash method from argument (default: div0)
    const char* method = (argc >= 2) ? argv[1] : "div0";

    int p = 0;

    // helper lambdas would be nice but we're freestanding, so just branch:
    if (seq(method, "div0")) {
        p = sappend(out, p, maxo, "Crash: CPU divide-by-zero (#DE, vector 0)\n");
        // inline asm - compiler cannot optimise this away
        __asm__ __volatile__(
            "xorl %%ecx, %%ecx\n\t"   // ecx = 0
            "movl $1, %%eax\n\t"       // eax = 1
            "xorl %%edx, %%edx\n\t"    // edx = 0  (edx:eax = dividend)
            "divl %%ecx\n\t"           // divide by zero, which raises #de.
            ::: "eax", "ecx", "edx", "memory"
        );
    } else if (seq(method, "null")) {
        p = sappend(out, p, maxo, "Crash: NULL pointer write (#PF, vector 14)\n");
        // write to address 0 - guaranteed page fault
        __asm__ __volatile__(
            "xorl %%eax, %%eax\n\t"
            "movl $0xDEAD, (%%rax)\n\t"
            ::: "eax", "memory"
        );
    } else if (seq(method, "ud2")) {
        p = sappend(out, p, maxo, "Crash: Invalid opcode (#UD, vector 6)\n");
        // ud2 - guaranteed invalid-opcode exception
        __asm__ __volatile__("ud2" ::: "memory");
    } else if (seq(method, "int3")) {
        p = sappend(out, p, maxo, "Crash: Breakpoint trap (#BP, vector 3)\n");
        __asm__ __volatile__("int $3" ::: "memory");
    } else if (seq(method, "overflow")) {
        p = sappend(out, p, maxo, "Crash: Stack overflow (recursive)\n");
        // infinite recursion - will blow the stack and page-fault
        cmd_crash(sh, argc, argv, out, maxo);
    } else if (seq(method, "gpf")) {
        p = sappend(out, p, maxo, "Crash: General protection fault (#GP, vector 13)\n");
        // load a bogus value into a segment register, which raises #gp.
        __asm__ __volatile__(
            "movw $0xFFFF, %%ax\n\t"
            "movw %%ax, %%ds\n\t"
            ::: "eax", "memory"
        );
    } else {
        if (const char* m = GuardTest::Panic(method)) return sappend(out, p, maxo, m);   // rbp rsp irq lock two
        p = sappend(out, p, maxo, "Usage: crash [div0|null|ud2|int3|gpf|overflow|rbp|rsp|irq|lock|two]\n");
        p = sappend(out, p, maxo, "  div0     - Divide-by-zero (#DE)\n");
        p = sappend(out, p, maxo, "  null     - NULL ptr write (#PF)\n");
        p = sappend(out, p, maxo, "  ud2      - Invalid opcode (#UD)\n");
        p = sappend(out, p, maxo, "  int3     - Breakpoint (#BP)\n");
        p = sappend(out, p, maxo, "  gpf      - General protection (#GP)\n");
        p = sappend(out, p, maxo, "  overflow - Stack overflow (#PF)\n");
    }

    return p; // unreachable for real crashes
}

// display: list outputs and arrange them; changes are queued to the gui loop.
// display on|off N (never output 0)   display primary N (menu bar, dock, icons)
// display swap A B   display layout h|v   display scale [PCT] (100 125 150 200)
int cmd_display(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    int p = 0;
    auto num_arg = [&](int i) -> int {
        if (i >= argc || !argv[i] || argv[i][0] < '0' || argv[i][0] > '9') return -1;
        int v = 0; for (const char* c = argv[i]; *c >= '0' && *c <= '9'; c++) v = v * 10 + (*c - '0');
        return v;
    };
    if (argc >= 2 && seq(argv[1], "scale")) {
        int v = num_arg(2);
        if (v < 0) {
            p = sappend(out, p, maxo, "ui scale: "); p = sappend_int(out, p, maxo, Graphics::GetUIScale());
            p = sappend(out, p, maxo, "%\nlogical "); p = sappend_int(out, p, maxo, Graphics::GetWidth());
            p = sappend(out, p, maxo, "x"); p = sappend_int(out, p, maxo, Graphics::GetHeight());
            p = sappend(out, p, maxo, "\n");
        } else if (v < 100 || v > 300) {
            p = sappend(out, p, maxo, "scale must be 100..300 (steps 100 125 150 200)\n");
        } else {
            Graphics::RequestUIScale(v);
            p = sappend(out, p, maxo, "ui scale requested: "); p = sappend_int(out, p, maxo, v);
            p = sappend(out, p, maxo, "%\n");
        }
        return 0;
    }
    if (argc >= 2 && !seq(argv[1], "list")) {
        bool multi = Graphics::MultiActive();
        if (!multi) { p = sappend(out, p, maxo, "multi-monitor is not active (single output)\n"); return 1; }
        int a = num_arg(2), b = num_arg(3);
        if (seq(argv[1], "on") && a >= 0)            Graphics::RequestOutputOp(1, a, 0);
        else if (seq(argv[1], "off") && a > 0)       Graphics::RequestOutputOp(2, a, 0);
        else if (seq(argv[1], "primary") && a > 0)   Graphics::RequestOutputOp(3, a, 0);
        else if (seq(argv[1], "swap") && a >= 0 && b >= 0) Graphics::RequestOutputOp(6, a, b);
        else if (seq(argv[1], "layout") && argc >= 3 && (argv[2][0] == 'h' || argv[2][0] == 'v'))
            Graphics::RequestOutputOp(argv[2][0] == 'h' ? 4 : 5, 0, 0);
        else { p = sappend(out, p, maxo, "usage: display [list] | on N | off N | primary N | swap A B | layout h|v | scale [PCT]\n"); return 1; }
        p = sappend(out, p, maxo, "queued; applied at the next frame\n");
        return 0;
    }
    p = sappend(out, p, maxo, "outputs: "); p = sappend_int(out, p, maxo, Outputs::Connected());
    p = sappend(out, p, maxo, " connected, ui scale "); p = sappend_int(out, p, maxo, Graphics::GetUIScale());
    p = sappend(out, p, maxo, "%, desktop "); p = sappend_int(out, p, maxo, Graphics::GetWidth());
    p = sappend(out, p, maxo, "x"); p = sappend_int(out, p, maxo, Graphics::GetHeight());
    p = sappend(out, p, maxo, Outputs::Vertical() ? " (vertical)\n" : " (horizontal)\n");
    if (!Graphics::MultiActive()) {
        p = sappend(out, p, maxo, "  #0 single framebuffer, primary\n");
        return 0;
    }
    for (int i = 0; i < Outputs::Total(); i++) {
        const Output* o = Outputs::Get(i);
        if (!o) continue;
        p = sappend(out, p, maxo, "  #"); p = sappend_int(out, p, maxo, i);
        p = sappend(out, p, maxo, " "); p = sappend(out, p, maxo, o->name);
        p = sappend(out, p, maxo, o->connected ? " on  " : " off ");
        p = sappend(out, p, maxo, i == 0 ? "primary " : "        ");
        p = sappend(out, p, maxo, "at "); p = sappend_int(out, p, maxo, o->x);
        p = sappend(out, p, maxo, ","); p = sappend_int(out, p, maxo, o->y);
        p = sappend(out, p, maxo, " logical "); p = sappend_int(out, p, maxo, o->w);
        p = sappend(out, p, maxo, "x"); p = sappend_int(out, p, maxo, o->h);
        p = sappend(out, p, maxo, " hw "); p = sappend_int(out, p, maxo, o->pw);
        p = sappend(out, p, maxo, "x"); p = sappend_int(out, p, maxo, o->ph);
        p = sappend(out, p, maxo, " pitch "); p = sappend_int(out, p, maxo, (int)o->pitch);
        p = sappend(out, p, maxo, o->swap_rb ? " rgb" : " bgr");
        p = sappend(out, p, maxo, "\n");
    }
    return 0;
}

// re-runs the stage 0 intel display probe: same [igpu] lines into the
// serial log and into the terminal. read-only.
int cmd_gpuprobe(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    return IntelDisplayProbe::Run(out, maxo);
}

// re-runs the stage 1 dp aux probe (dpcd + edid reads, no modeset): the
// [igpu-aux] lines go to the serial log and the terminal. when stage 0 has
// no usable engine on record it reruns that first (serial only).
int cmd_gpuaux(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    if (!IntelDisplayProbe::Mmio()) IntelDisplayProbe::Run(nullptr, 0);
    return IntelDpAux::Run(out, maxo);
}

// gpumode has status, light, off and rate for the external dp sink, defaulting to
// 60 hz. the hypervisor (kurono.hyper=1) shows its tiles.
int cmd_hyper(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    auto eq = [](const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; };
    if (!Hyper::Active()) return sappend(out, 0, maxo, "The hypervisor is off (boot option kurono.hyper=1).\n");
    const uint64_t has = Hyper::Call(HV_CALL_COUNT, HV_COUNT_HAS);
    if (argc >= 2 && eq(argv[1], "word")) {
        if (has & 1) return sappend(out, 0, maxo, "There is a word already. Press Ctrl+Alt+Del, then F3, to change it.\n");
        const uint32_t said = Hyper::Setup();
        return sappend(out, 0, maxo, said == HV_SAID_SET ? "OK\n" : said == HV_SAID_SKIPPED ? "Later, then.\n" : "Not possible in this start: the hypervisor needs the built-in keyboard, a plain picture and a key from the EFI start.\n");
    }
    int p = sappend(out, 0, maxo, "The hypervisor is on.\n");
    p = sappend(out, p, maxo, has & 1 ? "Word: set\n" : "Word: none (hyper word)\n");
    p = sappend(out, p, maxo, has & 2 ? "Administrator password: known\n" : "Administrator password: not known, Kurono asks itself\n");
    p = sappend(out, p, maxo, has & 4 ? "Rescue code: set\n" : "Rescue code: none\n");
    p = sappend(out, p, maxo, has & 32 ? "Kept: closed with a key from the security chip\n" : has & 16 ? "Kept: closed with a key from the firmware, there is no security chip\n" : "Kept: until the next start only\n");
    p = sappend(out, p, maxo, has & 8 ? "Keyboard: Ctrl+Alt+Del goes to the hypervisor\n" : "Keyboard: none it can see\n");
    return p;
}
int cmd_gpumode(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    const char* sub = argc >= 2 ? argv[1] : "status";
    auto eq = [](const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; };
    if (!IntelDisplayProbe::Mmio()) IntelDisplayProbe::Run(nullptr, 0);
    if (eq(sub, "light")) {
        uint32_t hz = 0;
        if (argc >= 3) for (const char* c = argv[2]; *c >= '0' && *c <= '9'; c++) hz = hz * 10 + (uint32_t)(*c - '0');
        return IntelModeset::Light(out, maxo, hz);
    }
    if (eq(sub, "off")) return IntelModeset::Off(out, maxo);
    if (eq(sub, "rate")) {
        // live switch of the lit pipe b timing, same path as Settings.
        uint32_t hz = 0;
        if (argc >= 3) for (const char* c = argv[2]; *c >= '0' && *c <= '9'; c++) hz = hz * 10 + (uint32_t)(*c - '0');
        if (!hz) return sappend(out, 0, maxo, "usage: gpumode rate HZ\n");
        int r = IntelModeset::SetRate(out, maxo, hz);
        if (r) {
            UIConfig::SetInt("display.dp_hz", (int)IntelModeset::CurrentHz(), true);
            UIConfig::Save();
            FramePacer::OutputsChanged();
        }
        return r;
    }
    if (eq(sub, "status")) return IntelModeset::Status(out, maxo);
    int p = sappend(out, 0, maxo, "usage: gpumode status | light [hz] | off | rate HZ\n");
    return p;
}

// gfxbench has the intel hardware cursor plane: status, on, off and test, plus the
// cursor and drag benchmark and the scissor switch.
int cmd_gfxbench(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    const char* sub = argc >= 2 ? argv[1] : "run";
    auto eq = [](const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; };
    out[0] = 0;
    if (eq(sub, "last")) {
        const char* s = GfxBench::LastSummary();
        scat(out, s[0] ? s : "no finished run yet", maxo);
        scat(out, "\n", maxo);
    } else if (eq(sub, "scissor")) {
        bool on = argc >= 3 && eq(argv[2], "on");
        Graphics::SetScissorEnabled(on);
        Graphics::MarkFullScreenDirty();
        Graphics::MarkUIDirty();
        scat(out, on ? "damage scissor rendering on\n" : "damage scissor rendering off\n", maxo);
    } else if (GfxBench::Start()) {
        scat(out, "gfxbench started: cursor 4 s, drag 4 s, idle 2 s. hands off the mouse; results in the log ([gfxbench]), then `gfxbench last`\n", maxo);
    } else {
        scat(out, "gfxbench is already running\n", maxo);
    }
    int n = 0; while (out[n]) n++;
    return n;
}

// gfxtrace: the last frames from the gui kproc's ring + a histogram, read
// straight from the shell context (no serial).
int cmd_gfxtrace(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    if (GfxTrace::DumpLast(out, maxo) <= 0) { out[0] = 0; scat(out, "gfxtrace: no data\n", maxo); }
    int m = 0; while (out[m]) m++;
    return m;
}

int cmd_gpuaccel(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    const char* sub = argc >= 2 ? argv[1] : "status";
    auto eq = [](const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; };
    if (eq(sub, "on") || eq(sub, "test")) {
        int p = IntelAccel::Enable(out, maxo);
        return p;
    }
    if (eq(sub, "off")) return IntelAccel::Off(out, maxo);
    if (eq(sub, "status")) {
        int p = IntelAccel::Status(out, maxo);
        if (p < maxo - 1) p += IntelGt::Status(out + p, maxo - p);
        return p;
    }
    // the blitter self-tests again (fill, copy, coherency, resubmit, throughput)
    if (eq(sub, "gttest")) return IntelGt::SelfTest(out, maxo);
    if (eq(sub, "gtoff")) {
        IntelGt::Off("gpuaccel gtoff");
        return sappend(out, 0, maxo, "gt off\n");
    }
    // page flip on its own, without re-running the cursor self-test.
    if (eq(sub, "flipon")) return IntelAccel::FlipEnable(out, maxo);
    if (eq(sub, "flipoff")) {
        IntelAccel::FlipDisable("gpuaccel flipoff");
        return sappend(out, 0, maxo, "page flip off, cpu present back\n");
    }
    return sappend(out, 0, maxo, "usage: gpuaccel status | on | off | test | flipon | flipoff | gttest | gtoff\n");
}

int cmd_gpu(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;

    // helper: append hex32
    auto app_hex = [&](uint32_t v) {
        const char* hx = "0123456789ABCDEF";
        char b[9]; int i = 0;
        for (int s = 28; s >= 0; s -= 4) b[i++] = hx[(v >> s) & 0xF];
        b[i] = 0;
        p = sappend(out, p, maxo, b);
    };
    auto app_num = [&](int v) {
        char b[16]; int i = 0;
        if (v < 0) { b[i++] = '-'; v = -v; }
        if (v == 0) { b[i++] = '0'; }
        else {
            char r[12]; int ri = 0;
            while (v) { r[ri++] = '0' + (v % 10); v /= 10; }
            while (ri--) b[i++] = r[ri];
        }
        b[i] = 0;
        p = sappend(out, p, maxo, b);
    };

    p = Cli::Title(out, p, maxo, "Graphics");

    const GpuProbeResult& gpr = GpuProbe::GetResult();
    p = Cli::Key(out, p, maxo, "found");
    app_num(gpr.count);
    p = sappend(out, p, maxo, "\n");

    p = Cli::Key(out, p, maxo, "layout");
    switch (gpr.topology) {
        case GPU_TOPO_SINGLE:           p = sappend(out, p, maxo, "Single GPU"); break;
        case GPU_TOPO_OPTIMUS_MUXLESS:  p = sappend(out, p, maxo, "NVIDIA Optimus (Muxless)"); break;
        case GPU_TOPO_OPTIMUS_MUX:      p = sappend(out, p, maxo, "NVIDIA Optimus (MUX)"); break;
        case GPU_TOPO_POWERXPRESS:      p = sappend(out, p, maxo, "AMD PowerXpress"); break;
        case GPU_TOPO_DUAL_DISCRETE:    p = sappend(out, p, maxo, "Dual Discrete"); break;
        case GPU_TOPO_VIRTUAL:          p = sappend(out, p, maxo, "Virtual GPU"); break;
        default:                        p = sappend(out, p, maxo, "Unknown"); break;
    }
    p = sappend(out, p, maxo, "\n\n");

    // list all probed gpus
    for (int i = 0; i < gpr.count && i < GPU_PROBE_MAX; i++) {
        const GpuInfo& g = gpr.gpus[i];
        p = sappend(out, p, maxo, "  ");
        p = Cli::Bold(out, p, maxo, g.desc);
        p = sappend_char(out, p, maxo, '\n');
        p = Cli::Key(out, p, maxo, "pci");
        app_num(g.bus); p = sappend(out, p, maxo, ":");
        app_num(g.device); p = sappend(out, p, maxo, ".");
        app_num(g.function);
        p = sappend_char(out, p, maxo, '\n');
        p = Cli::Key(out, p, maxo, "id"); p = sappend(out, p, maxo, "0x");
        app_hex(g.vendor_id);
        p = sappend(out, p, maxo, ":0x");
        app_hex(g.device_id);
        p = sappend_char(out, p, maxo, '\n');
        p = Cli::Key(out, p, maxo, "role");
        switch (g.role) {
            case GPU_ROLE_PRIMARY:   p = sappend(out, p, maxo, "main"); break;
            case GPU_ROLE_SECONDARY: p = sappend(out, p, maxo, "second"); break;
            case GPU_ROLE_VIRTUAL:   p = sappend(out, p, maxo, "virtual"); break;
            default:                 p = sappend(out, p, maxo, "unknown"); break;
        }
        p = sappend(out, p, maxo, "\n");
    }
    p = sappend(out, p, maxo, "\n");

    if (NvidiaGPU::IsDetected()) {
        const NvidiaGPUInfo& nv = NvidiaGPU::GetInfo();
        p = sappend(out, p, maxo, "  \033[1mNVIDIA\033[0m  ");
        p = sappend(out, p, maxo, nv.name);
        p = sappend(out, p, maxo, "\n  \033[90march\033[0m        ");
        p = sappend(out, p, maxo, NvidiaGPU::GetArchName());
        p = sappend(out, p, maxo, "  VRAM: ");
        app_num(nv.vram_mb);
        p = sappend(out, p, maxo, " MB  Mem: ");
        p = sappend(out, p, maxo, NvidiaGPU::GetMemTypeName());
        p = sappend(out, p, maxo, "\n  \033[90mbar0\033[0m        0x");
        app_hex((uint32_t)(nv.bar0 >> 32)); app_hex((uint32_t)(nv.bar0 & 0xFFFFFFFF));
        p = sappend(out, p, maxo, "  BAR1: 0x");
        app_hex((uint32_t)(nv.bar1 >> 32)); app_hex((uint32_t)(nv.bar1 & 0xFFFFFFFF));
        p = sappend(out, p, maxo, "\n  \033[90mstate\033[0m       ");
        switch (NvidiaGPU::GetState()) {
            case GPU_STATE_INITIALIZED: p = sappend(out, p, maxo, "\033[32mReady\033[0m"); break;
            case GPU_STATE_DETECTED:    p = sappend(out, p, maxo, "\033[33mDetected\033[0m"); break;
            case GPU_STATE_PASSTHROUGH: p = sappend(out, p, maxo, "\033[36mPassthrough\033[0m"); break;
            default:                    p = sappend(out, p, maxo, "Unknown"); break;
        }
        p = sappend(out, p, maxo, "\n\n");
    }

    if (AmdGPU::IsAvailable()) {
        const AmdGPUInfo& amd = AmdGPU::GetInfo();
        p = sappend(out, p, maxo, "  \033[1mAMD\033[0m  ");
        p = sappend(out, p, maxo, amd.name);
        p = sappend(out, p, maxo, "\n  \033[90march\033[0m        ");
        p = sappend(out, p, maxo, AmdGPU::GetArchName());
        p = sappend(out, p, maxo, "  DCE: ");
        p = sappend(out, p, maxo, AmdGPU::GetDisplayEngineName());
        p = sappend(out, p, maxo, "\n  \033[90munits\033[0m       ");
        app_num(amd.compute_units);
        p = sappend(out, p, maxo, "  SPs: ");
        app_num(amd.stream_processors);
        p = sappend(out, p, maxo, "  VRAM: ");
        app_num((int)(amd.vram_size / (1024*1024)));
        p = sappend(out, p, maxo, " MB");
        if (amd.resizable_bar) p = sappend(out, p, maxo, "  \033[32mReBAR\033[0m");
        if (amd.hardware_raytracing) p = sappend(out, p, maxo, "  \033[33mRT\033[0m");
        p = sappend(out, p, maxo, "\n  \033[90mbar0\033[0m        0x");
        app_hex((uint32_t)(amd.bar0 >> 32)); app_hex((uint32_t)(amd.bar0 & 0xFFFFFFFF));
        p = sappend(out, p, maxo, "\n\n");
    }

    if (IntelGPU::IsDetected()) {
        const IntelGPUInfo& ig = IntelGPU::GetInfo();
        p = sappend(out, p, maxo, "  \033[1mIntel\033[0m  ");
        p = sappend(out, p, maxo, ig.name);
        p = sappend(out, p, maxo, "\n  \033[90mfamily\033[0m      ");
        p = sappend(out, p, maxo, IntelGPU::GetGenName());
        p = sappend(out, p, maxo, "\n  \033[90mbar0\033[0m        0x");
        app_hex((uint32_t)(ig.bar0 >> 32)); app_hex((uint32_t)(ig.bar0 & 0xFFFFFFFF));
        p = sappend(out, p, maxo, " (MMIO)  BAR2: 0x");
        app_hex((uint32_t)(ig.bar2 >> 32)); app_hex((uint32_t)(ig.bar2 & 0xFFFFFFFF));
        p = sappend(out, p, maxo, " (GMADR)");
        if (ig.pipe_a.enabled) {
            p = sappend(out, p, maxo, "\n  \033[90mpipe a\033[0m      ");
            app_num(ig.pipe_a.width); p = sappend(out, p, maxo, "x");
            app_num(ig.pipe_a.height);
            p = sappend(out, p, maxo, " @ 0x");
            app_hex((uint32_t)ig.pipe_a.surface_addr);
        }
        if (ig.pipe_b.enabled) {
            p = sappend(out, p, maxo, "\n  \033[90mpipe b\033[0m      ");
            app_num(ig.pipe_b.width); p = sappend(out, p, maxo, "x");
            app_num(ig.pipe_b.height);
        }
        p = sappend(out, p, maxo, "\n\n");
    }

    p = Cli::Key(out, p, maxo, "drawn by");
    p = sappend(out, p, maxo, DisplayManager::GetBackendName());
    p = sappend(out, p, maxo, "\n");
    p = Cli::Key(out, p, maxo, "screen");
    app_num(Graphics::GetWidth()); p = sappend(out, p, maxo, "x");
    app_num(Graphics::GetHeight()); p = sappend(out, p, maxo, "x");
    app_num(Graphics::GetBpp());
    p = sappend(out, p, maxo, ", ");
    app_num(Graphics::GetPitch());
    p = sappend(out, p, maxo, " bytes a row\n");
    p = Cli::Key(out, p, maxo, "memory"); p = sappend(out, p, maxo, "0x");
    uintptr_t fb_a = (uintptr_t)Graphics::GetBuffer();
    app_hex((uint32_t)(fb_a >> 32)); app_hex((uint32_t)(fb_a & 0xFFFFFFFF));
    p = sappend(out, p, maxo, "\n");
    p = Cli::RowState(out, p, maxo, "write mode", Graphics::IsFramebufferWC() ? Cli::GOOD : Cli::BAD,
                      Graphics::IsFramebufferWC() ? "fast" : "slow");
    p = sappend(out, p, maxo, "\n");

    return p;
}

// serialize the in-memory kvfs tree to the persistent ext4 image so the desktop
// filesystem survives a reboot/shutdown. no-op if no ext4 target is mounted.
static bool persist_kvfs() {
    if (!PersistStore::Available()) return false;
    // mirror the kvfs user-data subtrees (/home, /etc, /root) to a real on-disk
    // KFS filesystem on the nvme data disk - re-seeded /usr binaries + the big
    // sample media are skipped (size-capped) and re-filled by the boot seeding.
    // KFS::WriteFile uses contiguous runs + multi-page dma, so this completes in
    // a handful of commands.
    return PersistStore::SaveTree();
}

int cmd_reboot(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    int p = sappend(out, 0, maxo, "Rebooting...\n");
    if (!PowerManager::Request(PowerManager::ACTION_RESTART, "shell reboot"))
        p = sappend(out, p, maxo, "reboot: another power action is already running\n");
    return p;
}

int cmd_shutdown(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    int p = sappend(out, 0, maxo, "Shutting down...\n");
    if (!PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "shell shutdown"))
        p = sappend(out, p, maxo, "shutdown: another power action is already running\n");
    return p;
}

// persisttest - prove the kvfs persistence loop end to end. first run writes a
// marker and flushes it to the ext4 data disk; after a reboot the boot-mount +
// restore brings it back, so a second run reports it survived.
int cmd_persisttest(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    const char* path = "/home/user/.persisttest";
    if (KVFS::Exists(path)) {
        char val[64]; val[0] = 0;
        KVFS::ReadString(path, val, (int)sizeof(val));
        int p = sappend(out, 0, maxo, "PERSIST OK: marker survived the reboot -> \"");
        p = sappend(out, p, maxo, val);
        p = sappend(out, p, maxo, "\"\n");
        return p;
    }
    if (KVFS::WriteString(path, "kurono-persist-v1") < 0) {
        KuronoShell::SetExitStatus(1);
        return sappend(out, 0, maxo, "PERSIST FAIL: could not write the marker file\n");
    }
    int p = sappend(out, 0, maxo, "PERSIST CREATED: wrote marker to ");
    p = sappend(out, p, maxo, path);
    p = sappend(out, p, maxo, "\n");
    if (PersistStore::Available()) {
        if (persist_kvfs()) {
            p = sappend(out, p, maxo, "PERSIST SAVED: kvfs written to the disk store; reboot + rerun to verify\n");
        } else {
            KuronoShell::SetExitStatus(1);
            p = sappend(out, p, maxo, "PERSIST FAIL: the save did not complete (see serial log)\n");
        }
    } else {
        p = sappend(out, p, maxo, "PERSIST WARN: no nvme data disk present -> will NOT survive a reboot\n");
    }
    return p;
}

// capture the framebuffer to a bmp; explicit path or auto-timestamped.
int cmd_screenshot(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    int p = 0;
    if (argc > 1) {
        if (Screenshot::CaptureToBMP(argv[1])) {
            p = sappend(out, p, maxo, "screenshot saved to ");
            p = sappend(out, p, maxo, argv[1]);
            p = sappend(out, p, maxo, "\n");
            NotificationManager::Post("Screenshot", argv[1],
                                      NotificationManager::ICON_SUCCESS, 3000);
        } else {
            p = sappend(out, p, maxo, "screenshot failed (could not encode/write ");
            p = sappend(out, p, maxo, argv[1]);
            p = sappend(out, p, maxo, ")\n");
        }
    } else {
        if (Screenshot::CaptureTimestamped()) {
            p = sappend(out, p, maxo, "screenshot saved to /home/user\n");
            NotificationManager::Post("Screenshot", "saved to /home/user",
                                      NotificationManager::ICON_SUCCESS, 3000);
        } else {
            p = sappend(out, p, maxo, "screenshot failed\n");
        }
    }
    return p;
}

// per-core current/base/turbo frequency + active governor.
int cmd_cpufreq(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    int n = CPUFreq::CPUCount();
    if (n <= 0) {
        return sappend(out, p, maxo, "cpufreq: no cpus reported\n");
    }
    for (int i = 0; i < n; i++) {
        const CPUFreq::CPUInfo* ci = CPUFreq::GetCPU((uint32_t)i);
        if (!ci || !ci->present) continue;
        p = sappend(out, p, maxo, "cpu");
        p = sappend_int(out, p, maxo, i);
        // 0 = the cpu does not say
        const struct { const char* name; int mhz; } hz[3] = {
            { ": cur ", (int)ci->cur_mhz }, { "  base ", (int)ci->base_mhz }, { "  turbo ", (int)ci->turbo_mhz } };
        for (int k = 0; k < 3; k++) {
            p = sappend(out, p, maxo, hz[k].name);
            if (hz[k].mhz <= 0) { p = sappend(out, p, maxo, "unknown"); continue; }
            p = sappend_int(out, p, maxo, hz[k].mhz);
            p = sappend(out, p, maxo, " MHz");
        }
        p = sappend(out, p, maxo, "  gov ");
        const char* gov = "unknown";
        switch (ci->governor) {
            case CPUFreq::GOV_PERFORMANCE: gov = "performance"; break;
            case CPUFreq::GOV_POWERSAVE:   gov = "powersave";   break;
            case CPUFreq::GOV_ONDEMAND:    gov = "ondemand";    break;
            case CPUFreq::GOV_SCHEDUTIL:   gov = "schedutil";   break;
            case CPUFreq::GOV_USERSPACE:   gov = "userspace";   break;
        }
        p = sappend(out, p, maxo, gov);
        p = sappend(out, p, maxo, "\n");
    }
    return p;
}

// soft power-off after persisting the desktop fs. does not return.
int cmd_poweroff(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    int p = sappend(out, 0, maxo, "Powering off...\n");
    if (!PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "shell poweroff"))
        p = sappend(out, p, maxo, "poweroff: another power action is already running\n");
    return p;
}

// the power worker saves, then the screen goes off and locks
int cmd_suspend(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    int p = sappend(out, 0, maxo, "Suspending...\n");
    if (!PowerManager::Request(PowerManager::ACTION_SLEEP, "shell suspend"))
        p = sappend(out, p, maxo, "suspend: another power action is already running\n");
    return p;
}

int cmd_restart(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    // re-initialize shell state and re-register all commands
    sh->Init();
    LinuxCmds::RegisterAll(sh);
    WindowsCmds::RegisterAll(sh);
    int p = 0;
    p = sappend(out, p, maxo, "\033[32mShell restarted.\033[0m\n");
    return p;
}

int cmd_sysinfo(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    int p = 0;
    const char* u = sh->GetVar("USER");
    p = Cli::Title(out, p, maxo, "Kurono", "0.7.9");
    p = Cli::Row(out, p, maxo, "version", "0.7.9");
    p = Cli::Row(out, p, maxo, "arch", "x86_64");
    p = Cli::Row(out, p, maxo, "user", u ? u : "user");
    p = Cli::Row(out, p, maxo, "commands", sh->EnvName(sh->GetEnv()));
    p = sappend_char(out, p, maxo, '\n');
    return p;
}

int cmd_bash(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    sh->SetEnv(ENV_LINUX);
    sh->SetVar("SHELL", "/bin/bash");
    sh->SetVar("PS1", "\\u@\\h:\\w$ ");
    int p = 0;
    p = sappend(out, p, maxo, "\033[32mSwitched to Linux (bash) environment.\033[0m\n");
    p = sappend(out, p, maxo, "Type 'switch kurono' or 'exit' to return.\n");
    return p;
}

int cmd_cmd(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    sh->SetEnv(ENV_WINDOWS);
    sh->SetVar("SHELL", "C:\\Windows\\System32\\cmd.exe");
    sh->SetVar("PS1", "C:\\> ");
    int p = 0;
    p = sappend(out, p, maxo, "\033[36mSwitched to Windows (cmd) environment.\033[0m\n");
    p = sappend(out, p, maxo, "Type 'switch kurono' or 'exit' to return.\n");
    return p;
}

int cmd_whoami(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    const char* u = sh->GetVar("USER");
    int p = sappend(out, 0, maxo, u ? u : "user");
    return sappend_char(out, p, maxo, '\n');
}

int cmd_uname(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    return LinuxCmds::cmd_uname(sh, argc, argv, out, maxo);
}

int cmd_hostname(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    const char* h = sh->GetVar("HOSTNAME");
    int p = sappend(out, 0, maxo, h ? h : "kurono");
    return sappend_char(out, p, maxo, '\n');
}

int cmd_date(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    DateTime dt = TimeManager::NowUTCDateTime();
    static const char* dow_names[] = {"Mon","Tue","Wed","Thu","Fri","Sat","Sun"};
    static const char* mon_names[] = {"","Jan","Feb","Mar","Apr","May","Jun",
                                       "Jul","Aug","Sep","Oct","Nov","Dec"};
    int p = 0;
    if (dt.dow >= 1 && dt.dow <= 7)
        p = sappend(out, p, maxo, dow_names[dt.dow - 1]);
    p = sappend_char(out, p, maxo, ' ');
    if (dt.mon >= 1 && dt.mon <= 12)
        p = sappend(out, p, maxo, mon_names[dt.mon]);
    p = sappend_char(out, p, maxo, ' ');
    p = sappend_int(out, p, maxo, dt.dom);
    p = sappend_char(out, p, maxo, ' ');
    if (dt.h < 10) p = sappend_char(out, p, maxo, '0');
    p = sappend_int(out, p, maxo, dt.h);
    p = sappend_char(out, p, maxo, ':');
    if (dt.m < 10) p = sappend_char(out, p, maxo, '0');
    p = sappend_int(out, p, maxo, dt.m);
    p = sappend_char(out, p, maxo, ':');
    if (dt.s < 10) p = sappend_char(out, p, maxo, '0');
    p = sappend_int(out, p, maxo, dt.s);
    p = sappend(out, p, maxo, " UTC ");
    p = sappend_int(out, p, maxo, dt.year);
    p = sappend_char(out, p, maxo, '\n');
    return p;
}

int cmd_uptime(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    return LinuxCmds::cmd_uptime(sh, argc, argv, out, maxo);
}

int cmd_usermode(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    if (!Userspace::IsReady()) {
        Userspace::Init();
    }

    Process* proc = Userspace::CreateDemoProcess();
    if (!proc) {
        return sappend(out, 0, maxo, "usermode: failed to create demo process\n");
    }

    int exit_code = Userspace::RunProcess(proc);
    int waited_exit = exit_code;
    if (Scheduler::WaitForProcess(proc, &waited_exit)) {
        exit_code = waited_exit;
        Scheduler::ReapProcess(proc);
    } else {
        Scheduler::DestroyProcess(proc);
    }

    int p = 0;
    p = sappend(out, p, maxo, "usermode: ring-3 demo exited with code ");
    p = sappend_int(out, p, maxo, exit_code);
    p = sappend_char(out, p, maxo, '\n');
    return p;
}

// run the embedded static ffmpeg as a real ring-3 linux process and capture
// its stdout/stderr back into the terminal. e.g. "ffmpeg -version" or
// "ffmpeg -i /tmp/in.wav /tmp/out.wav". paths like /tmp resolve into kvfs
// via LinuxSyscall::ResolvePath. single-threaded (the binary is built so;
// pass -threads 1 if a filter ever tries to spawn workers).
int cmd_ffmpeg(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (!Userspace::IsReady()) Userspace::Init();
    KAsset::EnsureVfsFile("/usr/bin/ffmpeg", "FFMPEG  ELF", _binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end);   // on demand
    if (!KVFS::Exists("/usr/bin/ffmpeg")) {
        return sappend(out, 0, mx, "ffmpeg: /usr/bin/ffmpeg not present in this build\n");
    }
    Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/ffmpeg", "ffmpeg");
    if (!proc) {
        return sappend(out, 0, mx, "ffmpeg: failed to load binary (out of memory?)\n");
    }
    // build a null-terminated argv copy (the shell's argv is not guaranteed
    // null-terminated, and build_initial_stack scans for the null).
    const char* av[40];
    if (argc > 39) return sappend(out, 0, mx, "too many arguments\n");
    int n = 0;
    for (int i = 0; i < argc; i++) av[n++] = argv[i];
    av[n] = nullptr;
    const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", "TMPDIR=/tmp", nullptr };

    LinuxSyscall::ClearConsoleOutput();
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);   // user program
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    if (p == 0) {
        p = sappend(out, 0, mx, "ffmpeg: exited (code ");
        p = sappend_int(out, p, mx, rc);
        p = sappend(out, p, mx, ")\n");
    }
    // free the process (stack + address space). DestroyProcess has a
    // double-free guard so this is safe on an already-exited task.
    Scheduler::DestroyProcess(proc);
    return p;
}

// recovery toolbox - musl-static rescue tools unpacked to /system/bin at boot
// from the embedded recovery_tools.tar. every name here is a shell command that
// runs /system/bin/<name> (linux /usr/bin/<name>) as a real ring-3 linux process and returns its
// stdout/stderr, same mechanism as cmd_ffmpeg above.
int cmd_rtool(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 1 || !argv[0]) return 0;
    char path[64] = "/system/bin/";
    int pl = 12;
    for (int i = 0; argv[0][i] && pl < 63; i++) path[pl++] = argv[0][i];
    path[pl] = 0;
    if (!KVFS::Exists(path)) {
        int p = sappend(out, 0, mx, argv[0]);
        return sappend(out, p, mx, ": not in this build (no recovery toolbox embedded)\n");
    }
    if (!Userspace::IsReady()) Userspace::Init();
    Process* proc = ElfLoader::LoadELF64FromVFS(path, argv[0]);
    if (!proc) {
        int p = sappend(out, 0, mx, argv[0]);
        return sappend(out, p, mx, ": failed to load binary\n");
    }
    const char* av[40];
    if (argc > 39) return sappend(out, 0, mx, "too many arguments\n");
    int n = 0;
    for (int i = 0; i < argc; i++) av[n++] = argv[i];
    av[n] = nullptr;
    bool pty = TerminalApp::PtyBegin();   // interactive tools (busybox sh) get a real tty
    bool from_user = LinuxSyscall::BridgeTty() >= 0;   // launched by a ring-3 shell
    // the terminal's own shell is `busybox sh`; it must run as the normal user
    // so everything typed into it is unprivileged and sudo is the way up. other
    // recovery tools launched by a kernel gate (rtest) stay privileged.
    bool term_shell = (seq(argv[0], "busybox") && argc > 1 &&
                       (seq(argv[1], "sh") || seq(argv[1], "-sh")));
    uint32_t rtool_uid = (from_user || term_shell) ? 1000u : 0u;
    // HOME follows the uid, so a user's shell does not get HOME=/root and write under
    // /root, which would hit the system-path approval prompt.
    const char* envp[] = { "PATH=/system/bin:/usr/bin", rtool_uid ? "HOME=/home/user" : "HOME=/root", "TMPDIR=/tmp",
                           pty ? "TERM=xterm-256color" : "TERM=dumb", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, rtool_uid, rtool_uid);
    if (pty) TerminalApp::PtyEnd();
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    p = sappend(out, p, mx, "[");
    p = sappend(out, p, mx, argv[0]);
    p = sappend(out, p, mx, " exited ");
    p = sappend_int(out, p, mx, rc);
    p = sappend(out, p, mx, "]\n");
    Scheduler::DestroyProcess(proc);
    return p;
}

// `audio [status|restart|stop|tone]` - audio diagnostics and recovery.
// restart reopens the active backend (usb audio included) without a reboot;
// stop force-frees every mixer stream so a stuck playback ends. both are also
// the backend of the /dev/kaudio command channel.
int cmd_audio(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int p = 0;
    const char* sub = (argc >= 2) ? argv[1] : "status";
    bool usb_active = (AudioServer::ActiveBackend() != nullptr) &&
                      AudioServer::ActiveBackend() == AudioServer::FindBackend("usbaudio");
    if (sub[0] == 'u' && sub[1] == 's' && sub[2] == 'e') {
        // audio use hda|usb - pick the backend by hand (also stops hotplug auto-switching)
        const char* want = (argc >= 3) ? argv[2] : "";
        const char* be = (want[0] == 'u') ? "usbaudio" : (want[0] == 'h') ? "hda" : nullptr;
        if (!be) return sappend(out, p, mx, "usage: audio use hda|usb\n");
        UsbAudio::NoteUserChoice();
        AudioServer::NoteUserChoice();   // also stops the kld auto-follow
        bool ok = AudioServer::UseBackend(be);
        p = sappend(out, p, mx, ok ? "audio: now using " : "audio: could not switch to ");
        p = sappend(out, p, mx, be);
        p = sappend(out, p, mx, ok ? "\n" : " (not present or failed, see serial)\n");
        usb_active = ok && be[0] == 'u';
    } else if (sub[0] == 'r') {
        const char* was = AudioServer::ActiveBackendName();
        bool ok = AudioServer::RestartActive();
        p = sappend(out, p, mx, ok ? "audio: restarted " : "audio: restart FAILED on ");
        p = sappend(out, p, mx, was ? was : "(none)");
        p = sappend(out, p, mx, ok ? "\n" : " (see serial [usbaudio]/[hda] log)\n");
    } else if (sub[0] == 's' && sub[1] == 't' && sub[2] == 'o') {
        int n = AudioServer::StopAllStreams();
        p = sappend(out, p, mx, "audio: stopped ");
        p = sappend_int(out, p, mx, n);
        p = sappend(out, p, mx, n == 1 ? " stream\n" : " streams\n");
    } else if (sub[0] == 't') {
        // short on purpose: PlayTone does not pace itself against the mixer
        // stream ring, so anything much past ~0.3 s is truncated
        AudioBackend* be = AudioServer::ActiveBackend();
        if (be && be->IsReady()) {
            AudioServer::PlayTone(440, 300, 70);
            p = sappend(out, p, mx, "audio: queued a 440 Hz 300 ms tone on ");
            p = sappend(out, p, mx, AudioServer::ActiveBackendName());
            p = sappend_char(out, p, mx, '\n');
        } else {
            KuronoShell::SetExitStatus(1);
            p = sappend(out, p, mx, "audio: no output is ready, nothing was played\n");
        }
    } else if (sub[0] != 's') {
        return sappend(out, p, mx, "usage: audio [status|restart|stop|tone|use hda|usb]\n");
    }
    static char buf[1536];
    p = sappend(out, p, mx, "backend: ");
    p = sappend(out, p, mx, AudioServer::ActiveBackendName());
    p = sappend(out, p, mx, "\n");
    if (UsbAudio::Present()) {
        UsbAudio::Describe(buf, (int)sizeof(buf));
        p = sappend(out, p, mx, buf);
    }
    if (!usb_active) {
        HDAudio::DumpInfo(buf, (int)sizeof(buf));
        p = sappend(out, p, mx, buf);
    }
    return p;
}

// `recovery` - the rescue entry point. bare: shows the drives, the os and the toolbox.
int cmd_recovery(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int p = 0;
    if (argc >= 2 && argv[1][0] == 'a' && argv[1][1] == 'i' && argv[1][2] == 0) {
        if (!KVFS::Exists("/usr/bin/dsai"))
            return sappend(out, 0, mx, "recovery: ai client not in this build\n");
        if (!Userspace::IsReady()) Userspace::Init();
        Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/dsai", "dsai");
        if (!proc) return sappend(out, 0, mx, "recovery: failed to load dsai\n");
        // join the rest of the line into one prompt argument
        static char prompt[1024];
        int q = 0;
        for (int i = 2; i < argc; i++) {
            for (int k = 0; argv[i][k] && q < 1022; k++) prompt[q++] = argv[i][k];
            if (i + 1 < argc && q < 1022) prompt[q++] = ' ';
        }
        prompt[q] = 0;
        if (q == 0) {
            const char* d = "Inspect the drives and filesystems on this machine and "
                            "report anything that looks damaged or unbootable.";
            for (; d[q] && q < 1022; q++) prompt[q] = d[q];
            prompt[q] = 0;
        }
        const char* av[] = { "dsai", prompt, nullptr };
        const char* envp[] = { "PATH=/usr/bin", "HOME=/root",
                               "DSAI_MODEL=deepseek-v4-flash", nullptr };
        LinuxSyscall::ClearConsoleOutput();
        int rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);   // user program
        p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
        if (p < 0) p = 0;
        out[p] = 0;
        p = sappend(out, p, mx, "[recovery ai exited ");
        p = sappend_int(out, p, mx, rc);
        p = sappend(out, p, mx, "]\n");
        Scheduler::DestroyProcess(proc);
        return p;
    }

    p = sappend(out, p, mx, "\n  \033[1mRecovery\033[0m\n\n  \033[1mSystem\033[0m\n");
    p += KuronoShell::Execute("kurono:uname -a", out + p, mx - p - 1);
    p = sappend(out, p, mx, "\n  \033[1mDrives\033[0m\n");
    p += KuronoShell::Execute("lsblk", out + p, mx - p - 1);
    p = sappend(out, p, mx, "\n  \033[1mTools\033[0m  \033[90m/usr/bin\033[0m\n");
    int shown = 0;
    for (int i = 0; RTOOL_NAMES[i]; i++) {
        char path[64] = "/system/bin/";
        int pl = 12;
        for (int k = 0; RTOOL_NAMES[i][k] && pl < 63; k++) path[pl++] = RTOOL_NAMES[i][k];
        path[pl] = 0;
        if (!KVFS::Exists(path)) continue;
        p = sappend(out, p, mx, RTOOL_NAMES[i]);
        p = sappend(out, p, mx, (++shown % 6) ? "  " : "\n");
    }
    if (!shown) p = sappend(out, p, mx, "(none embedded)");
    p = sappend(out, p, mx,
        "\n\nusage:\n"
        "  ntfsfix /dev/sda1          repair common ntfs damage, schedule chkdsk\n"
        "  ntfsfix -d /dev/sda1       clear the ntfs dirty flag\n"
        "  ntfsinfo -f -m /dev/sda1   ntfs volume details\n"
        "  e2fsck -n /dev/sda2        check an ext2/3/4 filesystem (read-only)\n"
        "  fsck.fat -n /dev/sda3      check a fat/efi partition (read-only)\n"
        "  testdisk /list             list disks and partition tables\n"
        "  photorec /d /tmp/rec /cmd /dev/sda search   carve lost files\n"
        "  chntpw -l <SAM>            list windows accounts\n"
        "  recovery ai <question>     ask the ai to diagnose this machine\n");
    return p;
}

// this runs the real claude code cli from the root file CLAUDE on the fat32
// partition. its env comes from shell variables and /etc/claude.env, and HOME is /home/user.
int cmd_claude(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    static char args[480];
    static char env[480];
    int n = 0;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        bool sp = false;
        for (int k = 0; a[k]; k++) if (a[k] == ' ') sp = true;
        if (n + 3 + (int)__builtin_strlen(a) >= (int)sizeof(args)) break;
        if (n) args[n++] = ' ';
        if (sp) args[n++] = '\'';
        for (int k = 0; a[k]; k++) args[n++] = (a[k] == '\'') ? '"' : a[k];
        if (sp) args[n++] = '\'';
    }
    args[n] = 0;
    int e = 0;
    static const char* const NAMES[] = { "ANTHROPIC_BASE_URL", "ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN",
                                         "CLAUDE_CODE_OAUTH_TOKEN", "ANTHROPIC_MODEL", "HTTPS_PROXY", "HTTP_PROXY", nullptr };
    for (int i = 0; NAMES[i]; i++) {
        const char* v = KuronoShell::GetVar(NAMES[i]);
        if (!v || !*v) continue;
        int nl = (int)__builtin_strlen(NAMES[i]), vl = (int)__builtin_strlen(v);
        bool sp = false;
        for (int k = 0; k < vl; k++) if (v[k] == ' ') sp = true;
        if (sp || e + nl + vl + 2 >= (int)sizeof(env)) continue;
        for (int k = 0; k < nl; k++) env[e++] = NAMES[i][k];
        env[e++] = '=';
        for (int k = 0; k < vl; k++) env[e++] = v[k];
        env[e++] = ' ';
    }
    // NAME=value lines with no spaces in values: /etc/claude.env, then the root file
    // CLAUDE.ENV on the KURONO partition, read only. exported shell variables came
    // first so they win; the values are never logged.
    for (int src = 0; src < 2; src++) {
        static char file[400];
        static const char ENV_83[11] = { 'C','L','A','U','D','E',' ',' ','E','N','V' };
        int fl = 0;
        if (src == 0) {
            fl = KVFS::ReadFile("/etc/claude.env", file, sizeof(file) - 1);
        } else {
            uint64_t fsz = 0;
            if (DiskLog::StatRootFile(ENV_83, &fsz) == 0 && fsz > 0 && fsz < sizeof(file) &&
                DiskLog::ReadRootFile(ENV_83, file, sizeof(file) - 1, nullptr) == 0)
                fl = (int)fsz;
        }
        if (fl > 0) {
            file[fl] = 0;
            int ls = 0;
            for (int k = 0; k <= fl; k++) {
                if (file[k] == '\n' || file[k] == '\r' || file[k] == 0) {
                    file[k] = 0;
                    const char* ln = file + ls;
                    int ll = (int)__builtin_strlen(ln);
                    bool eq = false, sp = false;
                    for (int q = 0; q < ll; q++) { if (ln[q] == '=') eq = true; if (ln[q] == ' ') sp = true; }
                    // a NAME already in env (an exported variable or an earlier file) wins: the
                    // process takes the first match.
                    bool dup = false;
                    if (eq) {
                        int nl2 = 0;
                        while (nl2 < ll && ln[nl2] != '=') nl2++;
                        for (int s0 = 0; s0 < e && !dup; ) {
                            int s1 = s0;
                            while (s1 < e && env[s1] != ' ') s1++;
                            if (s1 - s0 > nl2 && env[s0 + nl2] == '=') {
                                bool same = true;
                                for (int q = 0; q < nl2; q++) if (env[s0 + q] != ln[q]) { same = false; break; }
                                if (same) dup = true;
                            }
                            s0 = s1 + 1;
                        }
                    }
                    if (ll > 2 && ln[0] != '#' && eq && !sp && !dup && e + ll + 1 < (int)sizeof(env)) {
                        for (int q = 0; q < ll; q++) env[e++] = ln[q];
                        env[e++] = ' ';
                    }
                    ls = k + 1;
                }
            }
        }
    }
    env[e] = 0;
    char msg[256];
    msg[0] = 0;
    LinuxSyscall::ClearConsoleOutput();
    // from the desktop terminal, run attached to a pty: the terminal becomes a vt100
    // screen, keys go to claude's stdin, output is shown live
    bool pty = TerminalApp::PtyBegin();
    uint32_t cl_t0 = Timer::GetRealMs(); uint64_t cl_f0 = PMM::GetFreeMemory() >> 20;
    SerialLogger::Log("[claude] start from the terminal\r\n");
    int rc = ClaudeHost::Run(args, env, msg, sizeof(msg));
    if (pty) TerminalApp::PtyEnd();
    // no arguments and no text of claude in here
    SerialLogger::Log("[claude] ended after "); SerialLogger::LogDec((int)(Timer::GetRealMs() - cl_t0));
    SerialLogger::Log(" ms, exit "); SerialLogger::LogDec(rc);
    SerialLogger::Log(", free memory "); SerialLogger::LogDec((int)cl_f0);
    SerialLogger::Log(" to "); SerialLogger::LogDec((int)(PMM::GetFreeMemory() >> 20)); SerialLogger::Log(" MB\r\n");
    // keep ~/.claude (config, sessions, history) across a reboot: write the user-data
    // trees (/home, /etc, /root) to the persistent KFS volume now, not only at shutdown. no-op
    // without a writable KURONO.KFS; only that file is ever written.
    if (rc >= 0 && PersistStore::Available()) PersistStore::SaveTree();
    ClaudeHost::ReleaseImage();   // give the 300 mb image back while claude is not running
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    if (rc < 0 || (msg[0] && msg[0] != 'o')) {
        p = sappend(out, p, mx, msg[0] ? msg : "claude: could not start");
        p = sappend(out, p, mx, "\n");
    }
    return p;
}

// `opencode [args]` - runs the unmodified opencode cli (linux-x64-musl) from the OPENCODE root
// file. no args opens its tui on a pty in this terminal; `opencode run <prompt>` answers once.
// provider keys: exported variables below, then /etc/opencode.env and the OPENCODE.ENV root
// file (OpenCodeHost::AugmentExecEnv). values are never logged. ~/.local/share/opencode
// (sessions, auth) is saved to the persistent store after the run.
int cmd_opencode(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    static char args[2048];
    static char env[1024];
    int n = 0;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        bool sp = false;
        for (int k = 0; a[k]; k++) if (a[k] == ' ') sp = true;
        if (n + 3 + (int)__builtin_strlen(a) >= (int)sizeof(args)) break;
        if (n) args[n++] = ' ';
        if (sp) args[n++] = '\'';
        for (int k = 0; a[k]; k++) args[n++] = (a[k] == '\'') ? '"' : a[k];
        if (sp) args[n++] = '\'';
    }
    args[n] = 0;
    int e = 0;
    static const char* const NAMES[] = { "ANTHROPIC_API_KEY", "ANTHROPIC_BASE_URL", "OPENAI_API_KEY",
                                         "OPENROUTER_API_KEY", "DEEPSEEK_API_KEY", "GEMINI_API_KEY",
                                         "GOOGLE_GENERATIVE_AI_API_KEY", "GROQ_API_KEY", "XAI_API_KEY",
                                         "OPENCODE_API_KEY", "OPENCODE_CONFIG", "HTTPS_PROXY", "HTTP_PROXY", nullptr };
    for (int i = 0; NAMES[i]; i++) {
        const char* v = KuronoShell::GetVar(NAMES[i]);
        if (!v || !*v) continue;
        int nl = (int)__builtin_strlen(NAMES[i]), vl = (int)__builtin_strlen(v);
        bool sp = false;
        for (int k = 0; k < vl; k++) if (v[k] == ' ') sp = true;
        if (sp || e + nl + vl + 2 >= (int)sizeof(env)) continue;
        for (int k = 0; k < nl; k++) env[e++] = NAMES[i][k];
        env[e++] = '=';
        for (int k = 0; k < vl; k++) env[e++] = v[k];
        env[e++] = ' ';
    }
    env[e] = 0;
    char msg[320];
    msg[0] = 0;
    LinuxSyscall::ClearConsoleOutput();
    bool pty = TerminalApp::PtyBegin();
    int rc = OpenCodeHost::Run(args, env, msg, sizeof(msg));
    if (pty) TerminalApp::PtyEnd();
    for (int i = 0; i < e; i++) env[i] = 0;   // no key copy left in the static buffer
    if (rc >= 0 && PersistStore::Available()) PersistStore::SaveTree();
    OpenCodeHost::ReleaseImage();   // give the ~210 mb image back while opencode is not running
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    if (rc < 0 || (msg[0] && msg[0] != 'o')) {
        p = sappend(out, p, mx, msg[0] ? msg : "opencode: could not start");
        p = sappend(out, p, mx, "\n");
    }
    return p;
}

// run the embedded wl_shm wayland test client as a real ring-3 linux process.
// proves the compositor's shared-memory render path (memfd -> mmap -> SCM_RIGHTS
// -> wl_shm pool -> buffer -> commit). run it from a desktop terminal to see a
// blue toplevel window appear.
int cmd_wltest(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (!Userspace::IsReady()) Userspace::Init();
    if (!KVFS::Exists("/usr/bin/wl_shm_test")) {
        return sappend(out, 0, mx, "wltest: /usr/bin/wl_shm_test not present in this build\n");
    }
    Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/wl_shm_test", "wl_shm_test");
    if (!proc) {
        return sappend(out, 0, mx, "wltest: failed to load binary (out of memory?)\n");
    }
    // wltest gest: the touchpad gesture client
    const char* av[] = { "wl_shm_test", argc > 1 ? argv[1] : nullptr, nullptr };
    const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user",
                           "XDG_RUNTIME_DIR=/system/run/user/1000",
                           "WAYLAND_DISPLAY=wayland-0", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    const int uid = argc > 1 ? 0 : 1000;   // gest writes its lines to /dev/kmsg
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, uid, uid);   // user program
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    p = sappend(out, p, mx, "\nwltest: exited (code ");
    p = sappend_int(out, p, mx, rc);
    p = sappend(out, p, mx, ")\n");
    Scheduler::DestroyProcess(proc);
    return p;
}

// run the embedded pthreads smoke test - proves CLONE_THREAD + the futex-backed
// mutex (serialisation) + pthread_join. a correct run prints "counter=200000
// PASS".
int cmd_pthtest(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    if (!Userspace::IsReady()) Userspace::Init();
    if (!KVFS::Exists("/usr/bin/pthread_test")) {
        return sappend(out, 0, mx, "pthtest: /usr/bin/pthread_test not present in this build\n");
    }
    Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/pthread_test", "pthread_test");
    if (!proc) {
        return sappend(out, 0, mx, "pthtest: failed to load binary (out of memory?)\n");
    }
    const char* av[] = { "pthread_test", nullptr };
    const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);   // user program
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    // echo the test's own output to serial for the gate logs.
    SerialLogger::Log("[pthtest] out begin\r\n");
    if (out[0]) SerialLogger::Log(out);
    SerialLogger::Log("\r\n[pthtest] out end\r\n");
    p = sappend(out, p, mx, "\npthtest: exited (code ");
    p = sappend_int(out, p, mx, rc);
    p = sappend(out, p, mx, ")\n");
    Scheduler::DestroyProcess(proc);
    return p;
}

// L2 hole-cache self-test: 1e6 random insert/take/forget ops against a page
// bitmap model; no workload needed.
int cmd_mmapholetest(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (!LinuxSyscall::MmapReuseEnabled())
        return sappend(out, 0, mx, "mmapholetest: needs kurono.mmap.reuse=1\n");
    uint64_t ops = 1000000;
    if (argc > 1 && argv[1]) {
        uint64_t v = 0; bool any = false;
        for (const char* q = argv[1]; *q >= '0' && *q <= '9'; q++) { v = v * 10 + (uint64_t)(*q - '0'); any = true; }
        if (any && v) ops = v;
    }
    uint64_t done = 0, fails = 0;
    bool ok = LinuxSyscall::MmapHoleSelfTest(ops, &done, &fails);
    int p = sappend(out, 0, mx, "[mmrt2] ops=");
    p = sappend_int(out, p, mx, (int)done);
    p = sappend(out, p, mx, " fails=");
    p = sappend_int(out, p, mx, (int)fails);
    p = sappend(out, p, mx, ok ? " PASS\n" : " FAIL\n");
    SerialLogger::Log("[mmapholetest] out begin\r\n");
    SerialLogger::Log(out);
    SerialLogger::Log("[mmapholetest] out end\r\n");
    return p;
}

// L2 mmap hole reuse test. echoes the program output to serial so the result
// reaches the log (the terminal's text buffer is not serialized).
int cmd_mmapreuse(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (!Userspace::IsReady()) Userspace::Init();
    if (!KVFS::Exists("/usr/bin/mmap_reuse_test")) {
        return sappend(out, 0, mx, "mmapreuse: /usr/bin/mmap_reuse_test not present in this build\n");
    }
    Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/mmap_reuse_test", "mmap_reuse_test");
    if (!proc) {
        return sappend(out, 0, mx, "mmapreuse: failed to load binary (out of memory?)\n");
    }
    const char* sel = (argc > 1 && argv[1] && argv[1][0]) ? argv[1] : "all";
    const char* exp = LinuxSyscall::MmapReuseEnabled() ? "expect=1" : "expect=0";
    const char* av[] = { "mmap_reuse_test", sel, exp, nullptr };
    const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    SerialLogger::Log("[mmapreuse] out begin\r\n");
    if (out[0]) SerialLogger::Log(out);
    SerialLogger::Log("\r\n[mmapreuse] out end rc=");
    SerialLogger::LogDec(rc);
    SerialLogger::Log("\r\n");
    LinuxSyscall::MmapAuditDump();
    LinuxSyscall::MmapReuseDump();   // flush timeouts / unproven holes for the gate logs
    p = sappend(out, p, mx, "\nmmapreuse: exited (code ");
    p = sappend_int(out, p, mx, rc);
    p = sappend(out, p, mx, ")\n");
    Scheduler::DestroyProcess(proc);
    return p;
}

// run the embedded interruptible-sleep self-test. prints "[sleeptest] ..." and
// a final "SLEEPTEST PASS"/"SLEEPTEST FAIL n"; the runner logs the captured
// output to com1.
int cmd_sleeptest(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    if (!Userspace::IsReady()) Userspace::Init();
    if (!KVFS::Exists("/usr/bin/sleeptest")) {
        return sappend(out, 0, mx, "sleeptest: /usr/bin/sleeptest not present in this build\n");
    }
    Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/sleeptest", "sleeptest");
    if (!proc) {
        return sappend(out, 0, mx, "sleeptest: failed to load binary (out of memory?)\n");
    }
    const char* av[] = { "sleeptest", nullptr };
    const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    p = sappend(out, p, mx, "\nsleeptest: exited (code ");
    p = sappend_int(out, p, mx, rc);
    p = sappend(out, p, mx, ")\n");
    Scheduler::DestroyProcess(proc);
    return p;
}

// draw an error screen preview straight to the framebuffer (testing the
// renderer outside a real failure). the desktop repaints over it.
int cmd_kscreen(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    KScreen::Fb fb;
    if (!KernelPanic::GetFramebuffer(&fb.addr, &fb.pitch, &fb.width, &fb.height, &fb.bpp))
        return sappend(out, 0, mx, "kscreen: no framebuffer\n");
    KScreen::Screen s;
    KScreen::InitScreen(s);
    const char* mode = argc >= 2 ? argv[1] : "blue";
    char code[16];
    static const char* const kChoices[] = { "Use basic display", "Restart into Recovery", "Open terminal", "Restart" };
    if (mode[0] == 'r') {
        // the real panic layout (panic.cpp), sample values.
        int pct = 100;
        if (argc >= 3) { pct = 0; for (const char* q = argv[2]; *q >= '0' && *q <= '9'; q++) pct = pct * 10 + (*q - '0'); }
        KernelPanic::DrawPreview(pct);
        return sappend(out, 0, mx, "kscreen: panic preview drawn\n");
    }
    if (mode[0] == 'R') {
        s.tone = KScreen::TONE_RED;
        s.headline = "Kurono ran into a problem it couldn't recover from and needs to restart.";
        s.body = "A crash report was saved. When Kurono starts again it will show what happened.";
        KScreen::PanicStopCode(0x0E, code);
        s.tech = "PAGE_FAULT_IN_KERNEL  rip=scheduler_switch_to+0x3a  cr2=0x3  cpu=4";
        s.countdown = 10;
    } else if (mode[0] == 'c') {
        s.headline = "Your display driver couldn't be restarted.";
        s.body = "Your apps are still paused and safe. You can switch to the basic display driver and keep working, or restart.";
        KScreen::FormatStopCode(code, "DSP", 0x0201);
        s.tech = "i915  0000:00:02.0  8086:7d67  hang: no heartbeat for 5 s  (2 reloads failed)";
        s.choices = kChoices; s.nchoices = 4; s.selected = 0;
    } else {
        s.headline = "Your display driver stopped responding.";
        s.body = "Kurono paused your apps so nothing is lost and is restarting the driver.";
        KScreen::FormatStopCode(code, "DSP", 0x0201);
        s.tech = "i915  0000:00:02.0  8086:7d67  hang: no heartbeat for 5 s";
        s.progress = 0; s.progress_text = "Restarting, attempt 1 of 2";
    }
    s.code = code;
    SerialLogger::Log("[kscreen] drawing\r\n");
    KScreen::Draw(fb, s);
    SerialLogger::Log("[kscreen] drawn\r\n");
    return sappend(out, 0, mx, "kscreen: drawn\n");
}

// kos: screenshots, windows, settings, wifi, processes, logs, boot flags, kernel install
int cmd_kos(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    // `kos recovery ...` is the protected recovery copy
    if (argc >= 2 && argv[1] && argv[1][0] == 'r' && argv[1][1] == 'e' && argv[1][2] == 'c' && argv[1][3] == 'o' && argv[1][4] == 'v' && argv[1][5] == 'e' && argv[1][6] == 'r' && argv[1][7] == 'y' && !argv[1][8])
        return RecoveryCopy::Command(argc, argv, out, mx);
    if (argc >= 2 && argv[1] && argv[1][0] == 's' && argv[1][1] == 'w' && argv[1][2] == 'a' && argv[1][3] == 'p' && !argv[1][4]) {
        int st = KSwap::Command(argc, argv, out, mx);
        KuronoShell::SetExitStatus(st);
        int n = 0; while (out[n]) n++;
        return n;
    }
    return Kos::Command(argc, argv, out, mx);
}

// this is the fault injection command for the driver error flow.
int cmd_errscreen(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    return ErrorScreen::TestCommand(argc, argv, out, mx);
}

// this command switches between the two kernel slots.
int cmd_kslot(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    return KernelSlots::Command(argc, argv, out, mx);
}

// open the settings window, on a page when one is named.
int cmd_settings_open(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc >= 2 && argv[1] && argv[1][0]) SystemSettings::OpenPage(argv[1]);
    else SystemSettings::Open();
    return sappend(out, 0, mx, "settings: opened\n");
}

// run /usr/bin/signal_test (handlers, masks, sigaltstack) like sleeptest.
int cmd_sigtest(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    if (!Userspace::IsReady()) Userspace::Init();
    if (!KVFS::Exists("/usr/bin/signal_test"))
        return sappend(out, 0, mx, "sigtest: /usr/bin/signal_test not present in this build\n");
    Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/signal_test", "signal_test");
    if (!proc) return sappend(out, 0, mx, "sigtest: failed to load binary\n");
    const char* av[] = { "signal_test", nullptr };
    const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    p = sappend(out, p, mx, "\nsigtest: exited (code ");
    p = sappend_int(out, p, mx, rc);
    p = sappend(out, p, mx, ")\n");
    SerialLogger::Log(out);
    Scheduler::DestroyProcess(proc);
    return p;
}

// open FILE|URL: hand it to the desktop, which picks the program by kind
int cmd_open(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    if (argc != 2) return sappend(out, 0, mx, "usage: xdg-open FILE|URL\n");
    const char* a = argv[1];
    char path[256];
    int p = 0;
    if (a[0] != '/' && !OpenWith::url_ok(a)) {
        const char* cwd = sh->GetVar("PWD");
        OpenWith::put(path, p, sizeof(path), cwd ? cwd : "/");
        if (p && path[p - 1] != '/') OpenWith::put(path, p, sizeof(path), "/");
    }
    OpenWith::put(path, p, sizeof(path), a);
    if (!OpenWith::url_ok(path) && !KVFS::Exists(path)) return sappend(out, 0, mx, "xdg-open: no such file\n");
    if (!KuiLaunchQueueOpen(path)) return sappend(out, 0, mx, "xdg-open: not a path or link it can open\n");
    return 0;
}

// run the embedded close-on-exec / unix socket self-test; the output is
// mirrored to the serial log for headless rigs.
int cmd_fdtest(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    if (!Userspace::IsReady()) Userspace::Init();
    if (!KVFS::Exists("/usr/bin/fdtest"))
        return sappend(out, 0, mx, "fdtest: /usr/bin/fdtest not present in this build\n");
    // straight from the embedded blob: LoadELF64FromVFS wants a 64 mb heap
    // bounce buffer, which a busy desktop may not have.
    Process* proc = ElfLoader::LoadELF64(EmbeddedUserprogs::FdTestData(), EmbeddedUserprogs::FdTestSize(), "fdtest");
    if (!proc) return sappend(out, 0, mx, "fdtest: failed to load binary\n");
    const char* av[] = { "/usr/bin/fdtest", nullptr };
    const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);
    int p = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (p < 0) p = 0;
    out[p] = 0;
    p = sappend(out, p, mx, "fdtest: exited (code ");
    p = sappend_int(out, p, mx, rc);
    p = sappend(out, p, mx, ")\n");
    SerialLogger::Log(out);
    Scheduler::DestroyProcess(proc);
    return p;
}

// this launches firefox, installing it through kpkg first if needed. it is the
// entrypoint for the terminal and gui autorun, and unpacks xkeyboard-config at launch.
extern "C" {
    extern const unsigned char _binary_kurono_xkb_start[] __attribute__((weak));
    extern const unsigned char _binary_kurono_xkb_end[]   __attribute__((weak));
}
// these DejaVu fonts unpack to /system/fonts at firefox launch. without a real text
// font fontconfig returns no families and gecko aborts.
extern "C" {
    extern const unsigned char _binary_kurono_fonts_start[] __attribute__((weak));
    extern const unsigned char _binary_kurono_fonts_end[]   __attribute__((weak));
}
// these nss libraries unpack to /apps/firefox/lib. the firefox tar's libsoftokn3
// needs libsqlite3.so.0 but ships none, so softoken failed and https died.
extern "C" {
    extern const unsigned char _binary_kurono_nsslibs_start[] __attribute__((weak));
    extern const unsigned char _binary_kurono_nsslibs_end[]   __attribute__((weak));
}
// the decoders firefox has no copy of (h.264, hevc, aac, mp3): it dlopens libavcodec.so.59 from
// LD_LIBRARY_PATH, and without one most video sites say "install the required video codecs".
extern "C" {
    extern const unsigned char _binary_ffavc_so_start[] __attribute__((weak));
    extern const unsigned char _binary_ffavc_so_end[]   __attribute__((weak));
    extern const unsigned char _binary_ffavu_so_start[] __attribute__((weak));
    extern const unsigned char _binary_ffavu_so_end[]   __attribute__((weak));
}
// NSSLIB.TAR: unpack each file only where firefox has none of its own, so a complete
// package is never mixed with these (the 140.11 one lacks softoken, freebl and the
// root certificates, which are dlopened and so were missed by its dependency walk:
// no https page opened at all). ustar, regular files only.
static bool ff_unpack_nss(const uint8_t* t, uint32_t len) {
    bool all = true;
    KVFS::Mkdirs("/apps/firefox/lib");
    for (uint32_t o = 0; o + 512 <= len && t[o]; ) {
        const uint8_t* h = t + o;
        uint64_t sz = 0;
        for (int i = 124; i < 136; i++) if (h[i] >= '0' && h[i] <= '7') sz = sz * 8 + (uint64_t)(h[i] - '0');
        if (sz > len - o - 512) return false;
        if (h[156] == '0' || !h[156]) {
            char path[160];
            static const char pre[] = "/apps/firefox/";
            int n = 0;
            for (; pre[n]; n++) path[n] = pre[n];
            for (int i = 0; i < 100 && h[i] && n < (int)sizeof(path) - 1; i++) path[n++] = (char)h[i];
            path[n] = 0;
            if (!KVFS::Exists(path)) {
                if (KVFS::WriteFile(path, h + 512, (uint32_t)sz) != KVFS_OK) all = false;
                else KVFS::Chmod(path, 0755);
            }
        }
        o += 512 + (uint32_t)((sz + 511) & ~511ull);
    }
    return all;
}


// embedded icu common data (Makefile objcopy of assets/icu/icudt78l.dat).
// weak so a build without the file still links.
extern "C" {
    extern const unsigned char _binary_kurono_icudt_start[] __attribute__((weak));
    extern const unsigned char _binary_kurono_icudt_end[]   __attribute__((weak));
}
// embedded gdk-pixbuf 2.42 (Makefile objcopy of assets/gdk-pixbuf); weak like
// the icu data.
extern "C" {
    extern const unsigned char _binary_kurono_pixbuf_start[] __attribute__((weak));
    extern const unsigned char _binary_kurono_pixbuf_end[]   __attribute__((weak));
}

// the firefox runtime assets are linked in by default; a KURONO_PACK_FFRT=1 build
// loads them from the KURONO partition root the first time firefox starts
// (8.3 names, see KAsset).
static const uint8_t* ff_asset(const char* name83, const uint8_t* s, const uint8_t* e, uint32_t* len) {
    if (KAsset::Linked(s, e)) { *len = (uint32_t)(e - s); return s; }
    const uint8_t* d = KAsset::Data(name83, s, e);
    *len = d ? KAsset::Size(name83, s, e) : 0;
    return *len ? d : nullptr;
}

// delivery: a default build links the five firefox runtime assets. on the first
// launch where the KURONO root does not have one, write the linked copy out
// (8.3 name) so a later KURONO_PACK_FFRT build finds it. this is what lets an
// unmodified gold disk (FIREFOX.TAR only) become self-sufficient after one boot.
// a pack-only build has no linked copy and simply uses what is on the volume.
static void ff_deliver(const char* name83, const uint8_t* s, const uint8_t* e) {
    if (!KAsset::Linked(s, e)) return;
    uint64_t have = 0;
    if (DiskLog::StatRootFile(name83, &have) == 0) return;
    uint32_t len = (uint32_t)(e - s);
    int rc = DiskLog::WriteRootFile(name83, s, len);
    SerialLogger::Log("[ffseed] ");
    for (int i = 0; i < 8 && name83[i] != ' '; i++) { char c[2] = { name83[i], 0 }; SerialLogger::Log(c); }
    SerialLogger::Log(" len="); SerialLogger::LogDec((int)(len >> 10));
    SerialLogger::Log(" kB rc="); SerialLogger::LogDec(rc);
    SerialLogger::Log("\r\n");
}

// a minimal shared-mime-info database: gio's g_content_type_guess, which
// gdk-pixbuf uses to pick a loader, needs one, and the package ships none.
// without it no image type is recognised (gtk's resource icons have no file
// name to go by), so gtk aborts on its first icon. magic + globs2 cover the
// formats the built-in loaders decode.
static const unsigned char kMimeMagic[] = { 0x4d, 0x49, 0x4d, 0x45, 0x2d, 0x4d, 0x61, 0x67, 0x69, 0x63, 0x00, 0x0a, 0x5b, 0x35, 0x30, 0x3a, 0x69, 0x6d, 0x61, 0x67, 0x65, 0x2f, 0x70, 0x6e, 0x67, 0x5d, 0x0a, 0x3e, 0x30, 0x3d, 0x00, 0x08, 0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x0a, 0x5b, 0x35, 0x30, 0x3a, 0x69, 0x6d, 0x61, 0x67, 0x65, 0x2f, 0x6a, 0x70, 0x65, 0x67, 0x5d, 0x0a, 0x3e, 0x30, 0x3d, 0x00, 0x03, 0xff, 0xd8, 0xff, 0x0a, 0x5b, 0x35, 0x30, 0x3a, 0x69, 0x6d, 0x61, 0x67, 0x65, 0x2f, 0x67, 0x69, 0x66, 0x5d, 0x0a, 0x3e, 0x30, 0x3d, 0x00, 0x04, 0x47, 0x49, 0x46, 0x38, 0x0a, 0x5b, 0x35, 0x30, 0x3a, 0x69, 0x6d, 0x61, 0x67, 0x65, 0x2f, 0x62, 0x6d, 0x70, 0x5d, 0x0a, 0x3e, 0x30, 0x3d, 0x00, 0x02, 0x42, 0x4d, 0x0a, 0x5b, 0x35, 0x30, 0x3a, 0x69, 0x6d, 0x61, 0x67, 0x65, 0x2f, 0x76, 0x6e, 0x64, 0x2e, 0x6d, 0x69, 0x63, 0x72, 0x6f, 0x73, 0x6f, 0x66, 0x74, 0x2e, 0x69, 0x63, 0x6f, 0x6e, 0x5d, 0x0a, 0x3e, 0x30, 0x3d, 0x00, 0x04, 0x00, 0x00, 0x01, 0x00, 0x0a };
// this embeds gschemas.compiled for gtk3, since firefox ships no settings schemas.
static const unsigned char kGSchemasCompiled[] = {
    0x47, 0x56, 0x61, 0x72, 0x69, 0x61, 0x6e, 0x74, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00,
    0xac, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x28, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x04, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x61, 0x04, 0x0c, 0x93, 0x03, 0x00, 0x00, 0x00,
    0xac, 0x00, 0x00, 0x00, 0x1c, 0x00, 0x48, 0x00, 0xc8, 0x00, 0x00, 0x00, 0xc8, 0x02, 0x00, 0x00, 0xc0, 0x5b, 0x50, 0x3e,
    0x03, 0x00, 0x00, 0x00, 0x30, 0x06, 0x00, 0x00, 0x1d, 0x00, 0x48, 0x00, 0x50, 0x06, 0x00, 0x00, 0xc8, 0x06, 0x00, 0x00,
    0x75, 0xae, 0xde, 0x0c, 0x03, 0x00, 0x00, 0x00, 0x5a, 0x07, 0x00, 0x00, 0x1d, 0x00, 0x48, 0x00, 0x78, 0x07, 0x00, 0x00,
    0xd4, 0x07, 0x00, 0x00, 0x05, 0x15, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x25, 0x08, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x00,
    0x28, 0x08, 0x00, 0x00, 0x38, 0x08, 0x00, 0x00, 0xb5, 0x5a, 0xe1, 0xbc, 0x03, 0x00, 0x00, 0x00, 0x38, 0x08, 0x00, 0x00,
    0x16, 0x00, 0x48, 0x00, 0x50, 0x08, 0x00, 0x00, 0xc8, 0x08, 0x00, 0x00, 0x6f, 0x72, 0x67, 0x2e, 0x67, 0x74, 0x6b, 0x2e,
    0x53, 0x65, 0x74, 0x74, 0x69, 0x6e, 0x67, 0x73, 0x2e, 0x46, 0x69, 0x6c, 0x65, 0x43, 0x68, 0x6f, 0x6f, 0x73, 0x65, 0x72,
    0x00, 0x00, 0x00, 0x28, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00,
    0x07, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00,
    0x0d, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00,
    0x8a, 0x22, 0x43, 0x70, 0x11, 0x00, 0x00, 0x00, 0xc8, 0x02, 0x00, 0x00, 0x0c, 0x00, 0x76, 0x00, 0xd8, 0x02, 0x00, 0x00,
    0x0a, 0x03, 0x00, 0x00, 0xdf, 0xc2, 0x53, 0x05, 0x11, 0x00, 0x00, 0x00, 0x0a, 0x03, 0x00, 0x00, 0x0f, 0x00, 0x76, 0x00,
    0x20, 0x03, 0x00, 0x00, 0x25, 0x03, 0x00, 0x00, 0x50, 0x35, 0x5b, 0x51, 0x11, 0x00, 0x00, 0x00, 0x25, 0x03, 0x00, 0x00,
    0x0d, 0x00, 0x76, 0x00, 0x38, 0x03, 0x00, 0x00, 0x7a, 0x03, 0x00, 0x00, 0x89, 0xf2, 0xc0, 0x80, 0x11, 0x00, 0x00, 0x00,
    0x7a, 0x03, 0x00, 0x00, 0x10, 0x00, 0x76, 0x00, 0x90, 0x03, 0x00, 0x00, 0x95, 0x03, 0x00, 0x00, 0xd9, 0xa1, 0x01, 0x08,
    0x11, 0x00, 0x00, 0x00, 0x95, 0x03, 0x00, 0x00, 0x0b, 0x00, 0x76, 0x00, 0xa0, 0x03, 0x00, 0x00, 0xd6, 0x03, 0x00, 0x00,
    0x7f, 0xe6, 0x22, 0x4f, 0x11, 0x00, 0x00, 0x00, 0xd6, 0x03, 0x00, 0x00, 0x0b, 0x00, 0x76, 0x00, 0xe8, 0x03, 0x00, 0x00,
    0xed, 0x03, 0x00, 0x00, 0x07, 0xd1, 0x18, 0x94, 0x11, 0x00, 0x00, 0x00, 0xed, 0x03, 0x00, 0x00, 0x0c, 0x00, 0x76, 0x00,
    0x00, 0x04, 0x00, 0x00, 0x2a, 0x04, 0x00, 0x00, 0xfd, 0xcc, 0xd8, 0xec, 0x11, 0x00, 0x00, 0x00, 0x2a, 0x04, 0x00, 0x00,
    0x0b, 0x00, 0x76, 0x00, 0x38, 0x04, 0x00, 0x00, 0x82, 0x04, 0x00, 0x00, 0xc1, 0x5a, 0x17, 0x0f, 0x11, 0x00, 0x00, 0x00,
    0x82, 0x04, 0x00, 0x00, 0x0e, 0x00, 0x76, 0x00, 0x90, 0x04, 0x00, 0x00, 0x95, 0x04, 0x00, 0x00, 0xdf, 0x84, 0xcf, 0x05,
    0x11, 0x00, 0x00, 0x00, 0x95, 0x04, 0x00, 0x00, 0x0f, 0x00, 0x76, 0x00, 0xa8, 0x04, 0x00, 0x00, 0xb7, 0x04, 0x00, 0x00,
    0xc0, 0x7d, 0x7e, 0x0b, 0xff, 0xff, 0xff, 0xff, 0xb7, 0x04, 0x00, 0x00, 0x05, 0x00, 0x76, 0x00, 0xc0, 0x04, 0x00, 0x00,
    0xe2, 0x04, 0x00, 0x00, 0xac, 0xc4, 0x80, 0xae, 0x11, 0x00, 0x00, 0x00, 0xe2, 0x04, 0x00, 0x00, 0x0d, 0x00, 0x76, 0x00,
    0xf0, 0x04, 0x00, 0x00, 0xf8, 0x04, 0x00, 0x00, 0x08, 0x27, 0xe4, 0xf8, 0x11, 0x00, 0x00, 0x00, 0xf8, 0x04, 0x00, 0x00,
    0x0b, 0x00, 0x76, 0x00, 0x08, 0x05, 0x00, 0x00, 0x52, 0x05, 0x00, 0x00, 0x85, 0xad, 0x8c, 0x62, 0x11, 0x00, 0x00, 0x00,
    0x52, 0x05, 0x00, 0x00, 0x0b, 0x00, 0x76, 0x00, 0x60, 0x05, 0x00, 0x00, 0x6f, 0x05, 0x00, 0x00, 0xec, 0xc2, 0x37, 0xd4,
    0x11, 0x00, 0x00, 0x00, 0x6f, 0x05, 0x00, 0x00, 0x16, 0x00, 0x76, 0x00, 0x88, 0x05, 0x00, 0x00, 0x8d, 0x05, 0x00, 0x00,
    0x76, 0x62, 0x27, 0x10, 0x11, 0x00, 0x00, 0x00, 0x8d, 0x05, 0x00, 0x00, 0x0a, 0x00, 0x76, 0x00, 0x98, 0x05, 0x00, 0x00,
    0xd6, 0x05, 0x00, 0x00, 0xd0, 0x4f, 0xea, 0xb9, 0x11, 0x00, 0x00, 0x00, 0xd6, 0x05, 0x00, 0x00, 0x10, 0x00, 0x76, 0x00,
    0xe8, 0x05, 0x00, 0x00, 0xed, 0x05, 0x00, 0x00, 0x05, 0x15, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xed, 0x05, 0x00, 0x00,
    0x00, 0x00, 0x4c, 0x00, 0xf0, 0x05, 0x00, 0x00, 0x30, 0x06, 0x00, 0x00, 0x73, 0x74, 0x61, 0x72, 0x74, 0x75, 0x70, 0x2d,
    0x6d, 0x6f, 0x64, 0x65, 0x00, 0x00, 0x00, 0x00, 0x72, 0x65, 0x63, 0x65, 0x6e, 0x74, 0x00, 0x00, 0x65, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0x72, 0x65, 0x63, 0x65, 0x6e, 0x74, 0x00, 0x00, 0x00, 0x00, 0xff, 0x01, 0x00, 0x00, 0x00,
    0xff, 0x63, 0x77, 0x64, 0x00, 0x00, 0x00, 0xff, 0x07, 0x00, 0x28, 0x73, 0x28, 0x79, 0x61, 0x75, 0x29, 0x29, 0x6c, 0x61,
    0x73, 0x74, 0x2d, 0x66, 0x6f, 0x6c, 0x64, 0x65, 0x72, 0x2d, 0x75, 0x72, 0x69, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x28, 0x73, 0x29, 0x6c, 0x6f, 0x63, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x2d, 0x6d, 0x6f, 0x64, 0x65, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x70, 0x61, 0x74, 0x68, 0x2d, 0x62, 0x61, 0x72, 0x00, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0x70, 0x61, 0x74, 0x68, 0x2d, 0x62, 0x61, 0x72, 0x00, 0x00, 0xff, 0x01, 0x00, 0x00, 0x00,
    0xff, 0x66, 0x69, 0x6c, 0x65, 0x6e, 0x61, 0x6d, 0x65, 0x2d, 0x65, 0x6e, 0x74, 0x72, 0x79, 0x00, 0x00, 0x00, 0x00, 0xff,
    0x09, 0x00, 0x28, 0x73, 0x28, 0x79, 0x61, 0x75, 0x29, 0x29, 0x73, 0x68, 0x6f, 0x77, 0x2d, 0x73, 0x69, 0x7a, 0x65, 0x2d,
    0x63, 0x6f, 0x6c, 0x75, 0x6d, 0x6e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x28, 0x62, 0x29, 0x64, 0x61, 0x74,
    0x65, 0x2d, 0x66, 0x6f, 0x72, 0x6d, 0x61, 0x74, 0x72, 0x65, 0x67, 0x75, 0x6c, 0x61, 0x72, 0x00, 0x65, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0x72, 0x65, 0x67, 0x75, 0x6c, 0x61, 0x72, 0x00, 0x00, 0x00, 0xff, 0x01, 0x00, 0x00, 0x00,
    0xff, 0x77, 0x69, 0x74, 0x68, 0x2d, 0x74, 0x69, 0x6d, 0x65, 0x00, 0xff, 0x08, 0x00, 0x28, 0x73, 0x28, 0x79, 0x61, 0x75,
    0x29, 0x29, 0x73, 0x68, 0x6f, 0x77, 0x2d, 0x68, 0x69, 0x64, 0x64, 0x65, 0x6e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x28, 0x62, 0x29, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x2d, 0x66, 0x6f, 0x72, 0x6d, 0x61, 0x74, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x32, 0x34, 0x68, 0x00, 0x65, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x32, 0x34, 0x68,
    0x00, 0x00, 0x00, 0xff, 0x01, 0x00, 0x00, 0x00, 0xff, 0x31, 0x32, 0x68, 0x00, 0x00, 0x00, 0xff, 0x04, 0x00, 0x28, 0x73,
    0x28, 0x79, 0x61, 0x75, 0x29, 0x29, 0x74, 0x79, 0x70, 0x65, 0x2d, 0x66, 0x6f, 0x72, 0x6d, 0x61, 0x74, 0x00, 0x00, 0x00,
    0x63, 0x61, 0x74, 0x65, 0x67, 0x6f, 0x72, 0x79, 0x00, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xff, 0x6d, 0x69, 0x6d, 0x65, 0x00, 0x00, 0xff, 0x01, 0x00, 0x00, 0x00, 0xff, 0x64, 0x65, 0x73, 0x63, 0x72, 0x69, 0x70,
    0x74, 0x69, 0x6f, 0x6e, 0x00, 0x00, 0x00, 0xff, 0x02, 0x00, 0x00, 0x00, 0xff, 0x63, 0x61, 0x74, 0x65, 0x67, 0x6f, 0x72,
    0x79, 0x00, 0x00, 0xff, 0x09, 0x00, 0x28, 0x73, 0x28, 0x79, 0x61, 0x75, 0x29, 0x29, 0x65, 0x78, 0x70, 0x61, 0x6e, 0x64,
    0x2d, 0x66, 0x6f, 0x6c, 0x64, 0x65, 0x72, 0x73, 0x00, 0x00, 0x28, 0x62, 0x29, 0x77, 0x69, 0x6e, 0x64, 0x6f, 0x77, 0x2d,
    0x70, 0x6f, 0x73, 0x69, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0x00, 0x28, 0x28, 0x69, 0x69, 0x29, 0x29, 0x2e, 0x70, 0x61, 0x74, 0x68, 0x00, 0x00, 0x00, 0x00, 0x2f, 0x6f, 0x72, 0x67,
    0x2f, 0x67, 0x74, 0x6b, 0x2f, 0x73, 0x65, 0x74, 0x74, 0x69, 0x6e, 0x67, 0x73, 0x2f, 0x66, 0x69, 0x6c, 0x65, 0x2d, 0x63,
    0x68, 0x6f, 0x6f, 0x73, 0x65, 0x72, 0x2f, 0x00, 0x00, 0x73, 0x73, 0x69, 0x64, 0x65, 0x62, 0x61, 0x72, 0x2d, 0x77, 0x69,
    0x64, 0x74, 0x68, 0x00, 0x94, 0x00, 0x00, 0x00, 0x00, 0x28, 0x69, 0x29, 0x73, 0x6f, 0x72, 0x74, 0x2d, 0x63, 0x6f, 0x6c,
    0x75, 0x6d, 0x6e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x00, 0xff, 0x01, 0x00, 0x00, 0x00, 0xff, 0x73, 0x69, 0x7a,
    0x65, 0x00, 0x00, 0xff, 0x02, 0x00, 0x00, 0x00, 0xff, 0x74, 0x79, 0x70, 0x65, 0x00, 0x00, 0xff, 0x03, 0x00, 0x00, 0x00,
    0xff, 0x6d, 0x6f, 0x64, 0x69, 0x66, 0x69, 0x65, 0x64, 0x00, 0x00, 0xff, 0x05, 0x00, 0x28, 0x73, 0x28, 0x79, 0x61, 0x75,
    0x29, 0x29, 0x77, 0x69, 0x6e, 0x64, 0x6f, 0x77, 0x2d, 0x73, 0x69, 0x7a, 0x65, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0x00, 0x28, 0x28, 0x69, 0x69, 0x29, 0x29, 0x73, 0x6f, 0x72, 0x74, 0x2d, 0x64, 0x69, 0x72, 0x65,
    0x63, 0x74, 0x6f, 0x72, 0x69, 0x65, 0x73, 0x2d, 0x66, 0x69, 0x72, 0x73, 0x74, 0x00, 0x00, 0x00, 0x00, 0x00, 0x28, 0x62,
    0x29, 0x73, 0x6f, 0x72, 0x74, 0x2d, 0x6f, 0x72, 0x64, 0x65, 0x72, 0x00, 0x61, 0x73, 0x63, 0x65, 0x6e, 0x64, 0x69, 0x6e,
    0x67, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x61, 0x73, 0x63, 0x65, 0x6e, 0x64, 0x69,
    0x6e, 0x67, 0x00, 0xff, 0x01, 0x00, 0x00, 0x00, 0xff, 0x64, 0x65, 0x73, 0x63, 0x65, 0x6e, 0x64, 0x69, 0x6e, 0x67, 0x00,
    0x00, 0x00, 0x00, 0xff, 0x0a, 0x00, 0x28, 0x73, 0x28, 0x79, 0x61, 0x75, 0x29, 0x29, 0x73, 0x68, 0x6f, 0x77, 0x2d, 0x74,
    0x79, 0x70, 0x65, 0x2d, 0x63, 0x6f, 0x6c, 0x75, 0x6d, 0x6e, 0x00, 0x00, 0x01, 0x00, 0x28, 0x62, 0x29, 0x00, 0x00, 0x00,
    0x06, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x05, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00,
    0x0e, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00,
    0x0d, 0x00, 0x00, 0x00, 0x6f, 0x72, 0x67, 0x2e, 0x67, 0x74, 0x6b, 0x2e, 0x53, 0x65, 0x74, 0x74, 0x69, 0x6e, 0x67, 0x73,
    0x2e, 0x43, 0x6f, 0x6c, 0x6f, 0x72, 0x43, 0x68, 0x6f, 0x6f, 0x73, 0x65, 0x72, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x28,
    0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0xc0, 0x7d, 0x7e, 0x0b, 0xff, 0xff, 0xff, 0xff, 0xc8, 0x06, 0x00, 0x00, 0x05, 0x00, 0x76, 0x00, 0xd0, 0x06, 0x00, 0x00,
    0xf3, 0x06, 0x00, 0x00, 0x05, 0x15, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xf3, 0x06, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x00,
    0xf4, 0x06, 0x00, 0x00, 0xfc, 0x06, 0x00, 0x00, 0x5a, 0xe7, 0x65, 0x4f, 0x01, 0x00, 0x00, 0x00, 0xfc, 0x06, 0x00, 0x00,
    0x0e, 0x00, 0x76, 0x00, 0x10, 0x07, 0x00, 0x00, 0x42, 0x07, 0x00, 0x00, 0x1f, 0xa6, 0x62, 0xcc, 0x01, 0x00, 0x00, 0x00,
    0x42, 0x07, 0x00, 0x00, 0x0d, 0x00, 0x76, 0x00, 0x50, 0x07, 0x00, 0x00, 0x5a, 0x07, 0x00, 0x00, 0x2e, 0x70, 0x61, 0x74,
    0x68, 0x00, 0x00, 0x00, 0x2f, 0x6f, 0x72, 0x67, 0x2f, 0x67, 0x74, 0x6b, 0x2f, 0x73, 0x65, 0x74, 0x74, 0x69, 0x6e, 0x67,
    0x73, 0x2f, 0x63, 0x6f, 0x6c, 0x6f, 0x72, 0x2d, 0x63, 0x68, 0x6f, 0x6f, 0x73, 0x65, 0x72, 0x2f, 0x00, 0x00, 0x73, 0x00,
    0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x73, 0x65, 0x6c, 0x65, 0x63, 0x74, 0x65, 0x64, 0x2d, 0x63, 0x6f, 0x6c,
    0x6f, 0x72, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xf0, 0x3f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x3f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x3f,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x3f, 0x00, 0x28, 0x28, 0x62, 0x64, 0x64, 0x64, 0x64, 0x29, 0x29, 0x63, 0x75,
    0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x63, 0x6f, 0x6c, 0x6f, 0x72, 0x73, 0x00, 0x00, 0x28, 0x61, 0x28, 0x64, 0x64, 0x64, 0x64,
    0x29, 0x29, 0x6f, 0x72, 0x67, 0x2e, 0x67, 0x74, 0x6b, 0x2e, 0x53, 0x65, 0x74, 0x74, 0x69, 0x6e, 0x67, 0x73, 0x2e, 0x45,
    0x6d, 0x6f, 0x6a, 0x69, 0x43, 0x68, 0x6f, 0x6f, 0x73, 0x65, 0x72, 0x00, 0x00, 0x00, 0x00, 0x28, 0x03, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0xc0, 0x7d, 0x7e, 0x0b, 0xff, 0xff, 0xff, 0xff,
    0xd4, 0x07, 0x00, 0x00, 0x05, 0x00, 0x76, 0x00, 0xe0, 0x07, 0x00, 0x00, 0x03, 0x08, 0x00, 0x00, 0x05, 0x15, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0x03, 0x08, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x00, 0x04, 0x08, 0x00, 0x00, 0x08, 0x08, 0x00, 0x00,
    0x67, 0x0c, 0xcb, 0x1d, 0x01, 0x00, 0x00, 0x00, 0x08, 0x08, 0x00, 0x00, 0x0c, 0x00, 0x76, 0x00, 0x18, 0x08, 0x00, 0x00,
    0x25, 0x08, 0x00, 0x00, 0x2e, 0x70, 0x61, 0x74, 0x68, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2f, 0x6f, 0x72, 0x67,
    0x2f, 0x67, 0x74, 0x6b, 0x2f, 0x73, 0x65, 0x74, 0x74, 0x69, 0x6e, 0x67, 0x73, 0x2f, 0x65, 0x6d, 0x6f, 0x6a, 0x69, 0x2d,
    0x63, 0x68, 0x6f, 0x6f, 0x73, 0x65, 0x72, 0x2f, 0x00, 0x00, 0x73, 0x00, 0x02, 0x00, 0x00, 0x00, 0x72, 0x65, 0x63, 0x65,
    0x6e, 0x74, 0x2d, 0x65, 0x6d, 0x6f, 0x6a, 0x69, 0x00, 0x00, 0x00, 0x00, 0x00, 0x28, 0x61, 0x28, 0x28, 0x61, 0x75, 0x73,
    0x73, 0x29, 0x75, 0x29, 0x29, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x6f, 0x72, 0x67, 0x2e, 0x67, 0x74, 0x6b, 0x2e, 0x53, 0x65, 0x74, 0x74, 0x69, 0x6e, 0x67, 0x73,
    0x2e, 0x44, 0x65, 0x62, 0x75, 0x67, 0x00, 0x00, 0x00, 0x00, 0x00, 0x28, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0xc0, 0x7d, 0x7e, 0x0b, 0xff, 0xff, 0xff, 0xff,
    0xc8, 0x08, 0x00, 0x00, 0x05, 0x00, 0x76, 0x00, 0xd0, 0x08, 0x00, 0x00, 0xeb, 0x08, 0x00, 0x00, 0x05, 0x15, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0xeb, 0x08, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x00, 0xec, 0x08, 0x00, 0x00, 0xf4, 0x08, 0x00, 0x00,
    0xc1, 0xae, 0x3e, 0xd0, 0x01, 0x00, 0x00, 0x00, 0xf4, 0x08, 0x00, 0x00, 0x1b, 0x00, 0x76, 0x00, 0x10, 0x09, 0x00, 0x00,
    0x15, 0x09, 0x00, 0x00, 0x1f, 0x31, 0xb2, 0xbd, 0x01, 0x00, 0x00, 0x00, 0x15, 0x09, 0x00, 0x00, 0x11, 0x00, 0x76, 0x00,
    0x28, 0x09, 0x00, 0x00, 0x2d, 0x09, 0x00, 0x00, 0x2e, 0x70, 0x61, 0x74, 0x68, 0x00, 0x00, 0x00, 0x2f, 0x6f, 0x72, 0x67,
    0x2f, 0x67, 0x74, 0x6b, 0x2f, 0x73, 0x65, 0x74, 0x74, 0x69, 0x6e, 0x67, 0x73, 0x2f, 0x64, 0x65, 0x62, 0x75, 0x67, 0x2f,
    0x00, 0x00, 0x73, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x65, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x2d, 0x69,
    0x6e, 0x73, 0x70, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x2d, 0x6b, 0x65, 0x79, 0x62, 0x69, 0x6e, 0x64, 0x69, 0x6e, 0x67, 0x00,
    0x00, 0x00, 0x28, 0x62, 0x29, 0x69, 0x6e, 0x73, 0x70, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x2d, 0x77, 0x61, 0x72, 0x6e, 0x69,
    0x6e, 0x67, 0x00, 0x00, 0x01, 0x00, 0x28, 0x62, 0x29,
};
static const char kMimeGlobs2[] =
    "50:image/png:*.png\n"
    "50:image/jpeg:*.jpg\n"
    "50:image/jpeg:*.jpeg\n"
    "50:image/jpeg:*.jpe\n"
    "50:image/gif:*.gif\n"
    "50:image/bmp:*.bmp\n"
    "50:image/vnd.microsoft.icon:*.ico\n"
    ;

// one firefox instance at a time: a second launch is refused while the first is
// anywhere between cmd_firefox entry and exit, so it cannot start on the same profile
// while the first runs.
static volatile int g_ff_instance = 0;
struct FfInstanceGuard {
    bool held = false;
    bool take() {
        if (!Scheduler::SchedV2()) return true;
        int z = 0;
        held = __atomic_compare_exchange_n(&g_ff_instance, &z, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        return held;
    }
    void drop() { if (held) __atomic_store_n(&g_ff_instance, 0, __ATOMIC_RELEASE); held = false; }
    ~FfInstanceGuard() { drop(); }
};

#define FF_PROFILES "/home/user/.mozilla/firefox"
// the first start of a newer firefox: its profile begins as a copy of the newest older one,
// with logins, bookmarks and site data. the old profile is only read, so it is the backup and
// what the older firefox goes on with. the copy is made under another name, synced, and
// renamed when it is complete. false = it did not fit and nothing is left of it.
struct FfProfCopy { const char* to; int cut; uint32_t files; uint64_t bytes; bool ok; };
static void ff_prof_test_pause(const char* stage) {
    const char* c = Kos::Cmdline();
    if (!c) return;
    char want[56] = "kurono.ffprof.pause=";
    int wl = 20;
    for (int i = 0; stage[i] && wl < 55; i++) want[wl++] = stage[i];
    want[wl] = 0;
    for (const char* p = c; p && *p; p++) {
        if (p != c && p[-1] != ' ') continue;
        int i = 0;
        while (want[i] && p[i] == want[i]) i++;
        if (!want[i] && (!p[i] || p[i] == ' ')) {
            SerialLogger::Log("[fftl] profile test pause "); SerialLogger::Log(stage); SerialLogger::Log("\r\n");
            for (;;) Scheduler::SleepMs(1000);
        }
    }
}
static bool ff_prof_copy_one(void* c, const char* path, const KVFSEntry& e, int depth) {
    FfProfCopy& x = *(FfProfCopy*)c;
    auto is = [&](const char* n) { int i = 0; while (n[i] && e.name[i] == n[i]) i++; return !n[i] && !e.name[i]; };
    if (depth == 1 && (is("lock") || is(".parentlock"))) return true;   // of a running program
    PathBuf to;
    if (!to.ok()) return x.ok = false;
    VfsWalk::JoinPath(to, KVFS_MAX_PATH, x.to, path + x.cut);
    int r;
    if (e.type == KVFS_DIR || e.type == KVFS_MOUNTPOINT) r = KVFS::Mkdirs(to);
    else if (e.type == KVFS_FILE) {
        r = KVFS::Copy(path, to);
        const int n = KVFS::GetFileSize(path);
        if (r >= 0 && KVFS::GetFileSize(to) != n) r = -1;
        x.files++; x.bytes += n > 0 ? (uint64_t)n : 0;
    } else return true;
    KVFSStatInfo si;
    if (r >= 0 && KVFS::StatInfo(path, &si) == KVFS_OK) { KVFS::Chmod(to, (uint16_t)si.mode); KVFS::Chown(to, (uint16_t)si.uid, (uint16_t)si.gid); }
    if (r >= 0 && x.files == 1) ff_prof_test_pause("mid");
    return x.ok = r >= 0;
}
static void ff_cat(char* d, int cap, const char* a, const char* b) {
    int n = 0; while (*a && n < cap - 1) d[n++] = *a++; while (*b && n < cap - 1) d[n++] = *b++; d[n] = 0;
}
// the newest older profile firefox actually started, if any.
static bool ff_profile_source(int major, char* from, int cap) {
    char used[104];
    for (int v = major - 1; v > 140; v--) {
        char nm[16] = "/kurono.ff";
        nm[10] = (char)('0' + v / 100); nm[11] = (char)('0' + v / 10 % 10); nm[12] = (char)('0' + v % 10); nm[13] = 0;
        ff_cat(from, cap, FF_PROFILES, nm); ff_cat(used, sizeof(used), from, "/compatibility.ini");
        if (KVFS::Exists(used)) return true;
    }
    ff_cat(from, cap, FF_PROFILES, "/kurono.default");
    ff_cat(used, sizeof(used), from, "/compatibility.ini");
    return KVFS::Exists(used);
}
// the profile copy of the 153 start, when it still has to be made. size in bytes, 0 none.
struct FfProfBytes { uint64_t bytes; };
static bool ff_prof_bytes_one(void* c, const char* path, const KVFSEntry& e, int depth) {
    (void)depth;
    if (e.type != KVFS_FILE) return true;
    KVFSStatInfo si;
    if (KVFS::StatInfo(path, &si, true) == KVFS_OK) ((FfProfBytes*)c)->bytes += si.size;
    return true;
}
static uint64_t ff_prof_bytes(const char* path) {
    FfProfBytes c{0};
    VfsWalk::Walk(path, 0, ff_prof_bytes_one, &c);
    return c.bytes;
}
static uint64_t ff_next_copy_need() {
    if (KVFS::Exists(FF_PROFILES "/kurono.ff153/compatibility.ini")) return 0;
    char from[80];
    if (!ff_profile_source(153, from, sizeof(from))) return 0;
    return ff_prof_bytes(from);
}
// free room where the profile lives: the ext4 data volume when it serves /home, else KFS.
static bool ff_free_space(const char* path, uint64_t* free_b, uint64_t* total_b) {
    if (DataFs::Active() && VfsWalk::OnMount(path)) {
        Ext4Vol* v = DataFs::Volume();
        uint64_t blocks = 0, bfree = 0, files = 0, ffree = 0; uint32_t bs = 0;
        if (!v || v->StatFs(&blocks, &bfree, &files, &ffree, &bs) != 0 || !bs) return false;
        *free_b = bfree * (uint64_t)bs; *total_b = blocks * (uint64_t)bs;
        return true;
    }
    if (KFS::IsMounted()) { *free_b = KFS::FreeBytes(); *total_b = KFS::TotalBytes(); return true; }
    return false;
}
// sync the copy before its rename, so a power cut cannot leave a renamed, incomplete profile.
static bool ff_sync_profile(const char* path) {
    if (VfsWalk::OnMount(path)) {
        int r = DataFs::SyncAll();
        if (r != 0) { SerialLogger::Log("[fftl] profile sync failed on the data volume: "); SerialLogger::LogDec(r); SerialLogger::Log("\r\n"); return false; }
        return true;
    }
    if (PersistStore::Available()) {
        if (!PersistStore::SaveTree() || PersistStore::LeftOutKey()) {
            SerialLogger::Log("[fftl] profile sync failed on the store\r\n");
            return false;
        }
    }
    return true;
}
static bool ff_profile_carry(int major) {
    char to[80], tmp[80], from[80], used[104];
    ff_cat(to, sizeof(to), FF_PROFILES "/", g_ff_profile);
    ff_cat(used, sizeof(used), to, "/compatibility.ini");   // firefox writes it at its first start
    if (KVFS::Exists(used)) return true;
    if (!ff_profile_source(major, from, sizeof(from))) return true;   // no older firefox ever ran here
    ff_cat(tmp, sizeof(tmp), to, ".new");
    if (KVFS::Exists(tmp)) VfsWalk::RmTree(tmp);
    if (KVFS::Exists(to)) VfsWalk::RmTree(to);           // folders only, never started
    const uint32_t t0 = Timer::GetTicks();
    FfProfCopy x{tmp, 0, 0, 0, KVFS::Mkdirs(tmp) >= 0};
    while (from[x.cut]) x.cut++;
    x.cut++;                                             // the slash too
    if (x.ok) { KVFS::Chown(tmp, 1000, 1000); KVFS::Chmod(tmp, 0700); if (VfsWalk::Walk(from, 0, ff_prof_copy_one, &x) < 0) x.ok = false; }
    if (x.ok) { ff_prof_test_pause("copy"); x.ok = ff_sync_profile(tmp); }
    if (x.ok) { ff_prof_test_pause("sync"); x.ok = KVFS::Move(tmp, to) == KVFS_OK; }
    if (x.ok) ff_prof_test_pause("rename");
    if (!x.ok) VfsWalk::RmTree(tmp);
    SerialLogger::Log(x.ok ? "[fftl] profile carried over from " : "[fftl] profile NOT carried over from "); SerialLogger::Log(from);
    SerialLogger::Log(" files="); SerialLogger::LogDec((int)x.files);
    SerialLogger::Log(" kb="); SerialLogger::LogDec((int)(x.bytes >> 10));
    SerialLogger::Log(" ms="); SerialLogger::LogDec((int)(Timer::GetTicks() - t0)); SerialLogger::Log("\r\n");
    return x.ok;
}

// boot test hook (kurono.ffproftest=make:MB[:LEAVE], makefull:MB[:LEAVE], run):
// makes a synthetic 140 profile on the store, then runs the real profile carry.
struct FfProfSum { uint64_t h; uint64_t bytes; uint32_t files; int cut; uint8_t* buf; };
static bool ff_prof_sum_one(void* c, const char* path, const KVFSEntry& e, int depth) {
    (void)depth;
    FfProfSum& x = *(FfProfSum*)c;
    auto mix = [&](const uint8_t* p, uint32_t n) { for (uint32_t i = 0; i < n; i++) { x.h ^= p[i]; x.h *= 1099511628211ull; } };
    mix((const uint8_t*)e.name, (uint32_t)__builtin_strlen(e.name));
    if (e.type != KVFS_FILE) return true;
    x.files++;
    const char* rel = path + x.cut;
    mix((const uint8_t*)rel, (uint32_t)__builtin_strlen(rel));
    const uint32_t CH = 1u << 20;
    int isz = KVFS::GetFileSize(path);
    if (isz < 0) return false;
    uint32_t sz = (uint32_t)isz;
    for (uint32_t off = 0; off < sz; ) {
        uint32_t n = (sz - off) > CH ? CH : (sz - off);
        int got = KVFS::ReadFileAt(path, off, x.buf, n);
        if (got <= 0) return false;
        mix(x.buf, (uint32_t)got);
        off += (uint32_t)got;
    }
    x.bytes += sz;
    return true;
}
static uint64_t ff_prof_sum(const char* path, uint32_t* files_out, uint64_t* bytes_out) {
    uint8_t* buf = (uint8_t*)KernelHeap::Alloc(1u << 20);
    if (!buf) return 0;
    FfProfSum x{1469598103934665603ull, 0, 0, 0, buf};
    while (path[x.cut]) x.cut++;
    x.cut++;
    if (VfsWalk::Walk(path, 0, ff_prof_sum_one, &x) < 0) x.h = 0;
    KernelHeap::Free(buf);
    if (files_out) *files_out = x.files;
    if (bytes_out) *bytes_out = x.bytes;
    return x.h;
}
static void ff_prof_test_loghex(uint64_t h) {
    static const char hx[] = "0123456789abcdef";
    char b[17];
    for (int i = 0; i < 16; i++) b[i] = hx[(h >> (60 - i * 4)) & 15];
    b[16] = 0;
    SerialLogger::Log(b);
}
static char g_ffprof_spec[64];
static bool ff_pref(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
static void ff_prof_test_runner() {
    Scheduler::SleepMs(3000);
    char spec[64];
    int si = 0;
    for (; g_ffprof_spec[si] && si < 63; si++) spec[si] = g_ffprof_spec[si];
    spec[si] = 0;
    auto num = [](const char*& p, int def) { int v = 0, k = 0; while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; k++; } return k ? v : def; };
    const char* p = spec;
    bool make = ff_pref(p, "make:") || ff_pref(p, "makefull:");
    if (make) {
        bool full = ff_pref(p, "makefull:");
        p += full ? 9 : 5;
        int mb = num(p, 0), leave = 100;
        if (*p == ':') { p++; leave = num(p, 100); }
        const char* dir = FF_PROFILES "/kurono.default";
        KVFS::Mkdirs(dir);
        uint32_t fsz = 5 * 1024;
        const char* ci = "LastVersion=140.0\n";
        int cl = 0; while (ci[cl]) cl++;
        if (KVFS::WriteFile("/home/user/.mozilla/firefox/kurono.default/compatibility.ini", ci, (uint32_t)cl) < 0) SerialLogger::Log("[ffproftest] compat write failed\r\n");
        (void)fsz;
        // data files of 32 MB, a handle per file is not needed: WriteFile takes the buffer
        uint32_t left = (uint32_t)mb * 1024u * 1024u;
        int fi = 0;
        while (left) {
            char path[80]; int n = 0;
            const char* pre = FF_PROFILES "/kurono.default/data";
            while (pre[n]) { path[n] = pre[n]; n++; }
            path[n++] = (char)('0' + fi / 10); path[n++] = (char)('0' + fi % 10); path[n] = 0;
            uint32_t part = left > (32u << 20) ? (32u << 20) : left;
            uint8_t* b = (uint8_t*)KernelHeap::Alloc(part);
            if (!b) { SerialLogger::Log("[ffproftest] make OOM\r\n"); for (;;) Scheduler::SleepMs(1000); }
            for (uint32_t i = 0; i < part; i++) b[i] = (uint8_t)((i + fi) * 31 + (i >> 12));
            int w = KVFS::WriteFile(path, b, part);
            KernelHeap::Free(b);
            if (w < 0) { SerialLogger::Log("[ffproftest] make write failed\r\n"); break; }
            left -= part; fi++;
        }
        bool ok = true;
        if (DataFs::Active()) ok = DataFs::SyncAll() == 0; else ok = PersistStore::SaveTree();
        SerialLogger::Log(ok ? "[ffproftest] make saved\r\n" : "[ffproftest] make save FAILED\r\n");
        if (full) {
            uint64_t freeb = 0, tot = 0;
            ff_free_space(dir, &freeb, &tot);
            uint64_t keep = (uint64_t)leave << 20, safety = 32ull << 20;
            uint64_t fill = freeb > keep + safety ? freeb - keep - safety : 0;
            KVFS::Mkdirs("/home/user/ffill");
            uint64_t done = 0; int ff = 0;
            while (done < fill) {
                uint32_t part = (fill - done) > (32u << 20) ? (32u << 20) : (uint32_t)(fill - done);
                char path[64]; int n = 0;
                const char* pre = "/home/user/ffill/fill";
                while (pre[n]) { path[n] = pre[n]; n++; }
                path[n++] = (char)('0' + ff / 10); path[n++] = (char)('0' + ff % 10); path[n] = 0;
                uint8_t* b = (uint8_t*)KernelHeap::Alloc(part);
                if (!b) break;
                for (uint32_t i = 0; i < part; i++) b[i] = (uint8_t)((i + ff) * 17 + 5);
                int w = KVFS::WriteFile(path, b, part);
                KernelHeap::Free(b);
                if (w < 0) break;
                done += part; ff++;
            }
            bool ok2 = DataFs::Active() ? DataFs::SyncAll() == 0 : PersistStore::SaveTree();
            uint64_t free2 = 0, tot2 = 0; ff_free_space(dir, &free2, &tot2);
            SerialLogger::Log(ok2 ? "[ffproftest] fill saved" : "[ffproftest] fill save FAILED");
            SerialLogger::Log(" mb="); SerialLogger::LogDec((int)(done >> 20));
            SerialLogger::Log(" free_mb="); SerialLogger::LogDec((int)(free2 >> 20)); SerialLogger::Log("\r\n");
            ok = ok && ok2;
        }
        uint32_t files = 0; uint64_t bytes = 0;
        uint64_t sum = ff_prof_sum(dir, &files, &bytes);
        uint64_t free3 = 0, tot3 = 0; ff_free_space(dir, &free3, &tot3);
        SerialLogger::Log("[ffproftest] make ok="); SerialLogger::LogDec(ok ? 1 : 0);
        SerialLogger::Log(" src="); ff_prof_test_loghex(sum);
        SerialLogger::Log(" files="); SerialLogger::LogDec((int)files);
        SerialLogger::Log(" mb="); SerialLogger::LogDec((int)(bytes >> 20));
        SerialLogger::Log(" free_mb="); SerialLogger::LogDec((int)(free3 >> 20)); SerialLogger::Log("\r\n");
    } else if (ff_pref(p, "run")) {
        {
            const char* pn = "kurono.ff153"; int i = 0;
            for (; pn[i] && i < 15; i++) g_ff_profile[i] = pn[i];
            g_ff_profile[i] = 0;
        }
        bool ok = ff_profile_carry(153);
        uint32_t sf = 0, tf = 0; uint64_t sb = 0, tb = 0;
        uint64_t ssum = ff_prof_sum(FF_PROFILES "/kurono.default", &sf, &sb);
        uint64_t tsum = ff_prof_sum(FF_PROFILES "/kurono.ff153", &tf, &tb);
        uint64_t freeb = 0, tot = 0; ff_free_space(FF_PROFILES, &freeb, &tot);
        SerialLogger::Log("[ffproftest] run ok="); SerialLogger::LogDec(ok ? 1 : 0);
        SerialLogger::Log(" src="); ff_prof_test_loghex(ssum);
        SerialLogger::Log(" dst="); ff_prof_test_loghex(tsum);
        SerialLogger::Log(" files="); SerialLogger::LogDec((int)sf);
        SerialLogger::Log(" tfiles="); SerialLogger::LogDec((int)tf);
        SerialLogger::Log(" free_mb="); SerialLogger::LogDec((int)(freeb >> 20)); SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(1000);
}
void FfProfileTestStart(const char* spec) {
    int n = 0;
    for (; spec && spec[n] && n < 63; n++) g_ffprof_spec[n] = spec[n];
    g_ffprof_spec[n] = 0;
    Scheduler::SpawnKernelProcess("ffproftest", ff_prof_test_runner, PRIO_NORMAL, 64, 64 * 1024);
}

int cmd_firefox(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    // firefox use 140 | firefox use 153: which one the next launch starts.
    if (argc == 3 && seq(argv[1], "use")) {
        const bool old = seq(argv[2], "140");
        if (!old && !seq(argv[2], "153")) return sappend(out, 0, mx, "firefox: use 140 or use 153\n");
        UIConfig::SetInt("firefox.next", old ? 0 : 1, true);
        if (old) { /* keep a refusal until 153 is asked for again */ }
        else FfNextRefusalClear();
        g_ff_channel = -1;                                    // over the boot flag, or it would do nothing
        KVFS::Unlink("/system/lib/firefox-deps.manifest");    // the next launch looks at the package again
        return sappend(out, 0, mx, old ? "firefox: 140 from the next start, with its own profile as you left it\n"
                                       : "firefox: 153 from the next start\n");
    }
    // seed the partition with the linked firefox assets once, before anything
    // tries to read them (must run before RestoreApps/extract below).
    PrintService::InstallRuntime();   // libcups for firefox's print dialog
    PrintService::Ensure();
    ff_deliver("XKB     TAR", _binary_kurono_xkb_start, _binary_kurono_xkb_end);
    ff_deliver("FONTS   TAR", _binary_kurono_fonts_start, _binary_kurono_fonts_end);
    ff_deliver("NSSLIB  TAR", _binary_kurono_nsslibs_start, _binary_kurono_nsslibs_end);
    ff_deliver("ICUDT   DAT", _binary_kurono_icudt_start, _binary_kurono_icudt_end);
    ff_deliver("PIXBUF  SO ", _binary_kurono_pixbuf_start, _binary_kurono_pixbuf_end);
    (void)sh;
    FfInstanceGuard ff_one;
    if (!ff_one.take()) {
        SerialLogger::Log("[fftl] firefox already running - second launch refused\r\n");
        return sappend(out, 0, mx, "firefox: already running\n");
    }
    SerialLogger::Log("[fftl] cmd_firefox enter\r\n");   // launch timeline marker
    // write every log line to disk as printed until the first window paints (the
    // wayland first-paint marker turns it back off), so a freeze mid launch still
    // leaves a log that is current up to the last line.
    if (DiskLog::Ready()) { DiskLog::SetEagerLaunch(); SerialLogger::Log("[fftl] eager disk log ON until first paint\r\n"); }
    struct EagerOff { ~EagerOff() { if (DiskLog::LaunchPainted()) SerialLogger::Log("[fftl] launch ended, eager disk log OFF\r\n"); } } eager_off;
    if (!Userspace::IsReady()) Userspace::Init();
    SerialLogger::Log("[fftl] userspace ready\r\n");

    const char* url = (argc >= 2) ? argv[1] : nullptr;

    int p = 0;
    // boot skips the big /apps subtree because its 288 mb read stalled firefox before
    // the desktop. if firefox is installed on disk, restore it at launch.
    bool ff_installed_now = FirefoxLauncher::IsInstalled();
    SerialLogger::Log("[fftl] IsInstalled checked\r\n");
    {   // before a newer package replaces 140: the first 153 start copies the old profile.
        // no room for that copy: refuse 153 now, remember it and tell the user once.
        if (!g_ff_reinstall && FfNextUsable() && !FfNextRefused()) {
            uint64_t need = ff_next_copy_need();
            if (need) {
                uint64_t freeb = 0, tot = 0;
                const char* probe = FF_PROFILES "/kurono.default";
                if (!KVFS::Exists(probe)) probe = FF_PROFILES;
                if (ff_free_space(probe, &freeb, &tot)) {
                    uint64_t want = need + need / 8 + (8ull << 20);
                    if (freeb < want) {
                        FfNextRefuse();
                        SerialLogger::Log("[fftl] no room for the 153 profile copy: need_kb=");
                        SerialLogger::LogDec((int)(want >> 10));
                        SerialLogger::Log(" free_kb="); SerialLogger::LogDec((int)(freeb >> 10));
                        SerialLogger::Log(": 140 starts\r\n");
                        NotificationManager::Post("Firefox 153",
                            "Not enough free space to copy your profile. Firefox 140 starts instead; free some space, then run firefox use 153.",
                            NotificationManager::ICON_WARNING, 15000);
                    }
                }
            }
        }
    }
    // kurono.ffreinstall=1: a saved install is never replaced otherwise, so a new
    // package (FIREFOX.TAR on the KURONO partition, else the origin) could not
    // reach a machine that already has firefox. the fresh install persists over
    // the old one.
    {   // a new FIREFOX.TAR on the KURONO partition replaces the saved install once
        // on an ext4 data volume /apps is in place and nothing is in KURONO.KFS: the file in the
        // tree counts too, or a new package never replaced it there.
        if (!g_ff_reinstall && g_ff_auto_reinstall && !ff_installed_now &&
            (PersistStore::HasPersistedFirefox() || KVFS::Exists("/apps/firefox/firefox")) && FfPkgStampDiffers()) {
            g_ff_reinstall = true;
            SerialLogger::Log("[fftl] new FIREFOX.TAR on the partition: reinstalling over the saved install\r\n");
        }
    }
    // back from the next channel without a FIREFOX.TAR to compare: the newer
    // install is replaced all the same.
    if (!g_ff_reinstall && !ff_installed_now && !FfNextWanted() &&
        KVFS::Exists("/apps/firefox/application.ini") && FfInstalledMajor() > 140) {
        g_ff_reinstall = true;
        SerialLogger::Log("[fftl] the next firefox is installed and not asked for: reinstalling\r\n");
    }
    if (g_ff_reinstall) SerialLogger::Log("[fftl] ffreinstall: ignoring the saved install\r\n");
    if (!ff_installed_now && !g_ff_reinstall && PersistStore::HasPersistedFirefox()) {
        SerialLogger::Log("[fftl] HasPersistedFirefox yes\r\n");
        p = sappend(out, p, mx, "firefox: restoring persisted install from disk...\n");
        PersistStore::RestoreApps();
    }

    // IsInstalled() also gates on /system/lib/firefox-deps.manifest. That file lives under the
    // non-persisted /kurono/system tree, which is rebuilt fresh each boot. The deps themselves resolve
    // from the package's own /apps/firefox/lib, so this is only a boot-time stamp. Re-stamp it (and
    // re-apply the gecko root-guard chowns) whenever the install is present but the stamp is not.
    if (!g_ff_reinstall && KVFS::Exists("/apps/firefox/firefox") &&
        !KVFS::Exists("/system/lib/firefox-deps.manifest")) {
        KVFS::Mkdirs("/system/lib");
        KVFS::WriteString("/system/lib/firefox-deps.manifest",
                          "# firefox deps resolved from /apps/firefox/lib\n");
        SerialLogger::Log("[fftl] re-stamped /system/lib/firefox-deps.manifest (no reinstall)\r\n");
        // gecko runs as euid 0 and refuses when $HOME, the xdg dirs or $TMPDIR belong to
        // another uid. those dirs are rebuilt each boot owned by uid 1000, so this re-chowns them.
        KVFS::Chown("/home/user", 0, 0);
        KVFS::Chown("/home/user/.config", 0, 0);
        KVFS::Chown("/home/user/.cache", 0, 0);
        KVFS::Chown("/home/user/.local", 0, 0);
        KVFS::Chown("/home/user/.local/share", 0, 0);
        KVFS::Chown("/home/user/.mozilla", 0, 0);
        KVFS::Chown("/system/run/user/1000", 0, 0);
        KVFS::Chown("/tmp", 0, 0);
    }

    if (!FirefoxLauncher::IsInstalled()) {
        // the install runs in the kpkg-daemon worker instead of the kernel main loop, where
        // it would freeze the desktop; the worker is time-shared with the gui.
        if (!KpkgDaemon::RequestInstall("firefox")) {
            p = sappend(out, p, mx, "firefox: kpkg-daemon is busy with another install; try again shortly.\n");
            return p;
        }
        p = sappend(out, p, mx, "firefox: installing in the background (the desktop stays responsive)...\n");
        KpkgDaemon::JobStatus js;
        for (;;) {
            KpkgDaemon::GetStatus(&js);
            if (js.state == KpkgDaemon::KPKG_DONE || js.state == KpkgDaemon::KPKG_FAILED) break;
            // just sleep: SleepMs yields the cpu so the (separate) GUIProcess
            // keeps rendering the desktop + cursor and the daemon worker keeps
            // downloading/extracting. do NOT PumpUI here -- that would drive a
            // second full-screen blit from this thread, competing with the
            // worker's network recv and crawling the download to a halt.
            Scheduler::SleepMs(50);
        }
        if (js.state != KpkgDaemon::KPKG_DONE || !FirefoxLauncher::IsInstalled()) {
            if (js.state == KpkgDaemon::KPKG_FAILED && js.message[0]) {   // say why
                p = sappend(out, p, mx, "firefox: ");
                p = sappend(out, p, mx, js.message);
                p = sappend(out, p, mx, "\n");
            }
            p = sappend(out, p, mx, "firefox: background install failed; aborting launch.\n");
            return p;
        }
        // persist the fresh install (/apps/firefox) so the next boot restores it
        // from nvme instead of re-downloading + re-extracting it (saves ~145s per
        // run once an nvme data disk is attached).
        SerialLogger::Log("[fftl] SaveTree start\r\n");
        bool saved_ok = PersistStore::SaveTree();
        SerialLogger::Log(saved_ok ? "[fftl] SaveTree end ok\r\n" : "[fftl] SaveTree end FAILED\r\n");
        if (saved_ok)
            p = sappend(out, p, mx, "firefox: install persisted to disk for next boot.\n");
        // a fresh install (re-)enables the desktop icon, even if the user
        // deleted a previous one; the desktop sync picks it up within a tick.
        UIConfig::SetInt("desktop.firefox_icon", 1, true);
    }

    p = sappend(out, p, mx, "firefox: launching /apps/firefox/firefox via ld-kurono...\n");

    {
        int major = FfInstalledMajor();
        const char* name = "kurono.default";
        char next[16] = "kurono.ff";
        if (major > 140 && major < 1000) {
            next[9] = (char)('0' + major / 100); next[10] = (char)('0' + major / 10 % 10);
            next[11] = (char)('0' + major % 10); next[12] = 0;
            name = next;
        }
        int i = 0;
        for (; name[i] && i < 15; i++) g_ff_profile[i] = name[i];
        g_ff_profile[i] = 0;
        SerialLogger::Log("[fftl] firefox "); SerialLogger::LogDec(major);
        SerialLogger::Log(" profile "); SerialLogger::Log(g_ff_profile); SerialLogger::Log("\r\n");
        if (name == next && !ff_profile_carry(major)) {
            // better the old firefox with everything in it than the new one empty; remember
            // the refusal and say it once, so later starts do not unpack 153 and 140 again.
            if (!FfNextRefused()) {
                FfNextRefuse();
                SerialLogger::Log("[fftl] 153 profile not carried over: remembered, 140 starts\r\n");
                NotificationManager::Post("Firefox 153",
                    "Not enough free space to copy your profile. Firefox 140 starts instead; free some space, then run firefox use 153.",
                    NotificationManager::ICON_WARNING, 15000);
            }
            KVFS::Unlink("/system/lib/firefox-deps.manifest");
            g_ff_channel = 0;
            ff_one.drop();
            return cmd_firefox(sh, argc, argv, out, mx);
        }
    }

    // runs firefox through ld-kurono ExecPIE so the environment is ours; LSYS_EXECVE from
    // kernel context returns -ENOSYS.
    int fsz = KVFS::GetFileSize("/apps/firefox/firefox");
    if (fsz <= 0) {
        p = sappend(out, p, mx, "firefox: /apps/firefox/firefox missing or empty.\n");
        return p;
    }
    uint8_t* image = (uint8_t*)KernelHeap::Alloc((uint32_t)fsz);
    if (!image) { p = sappend(out, p, mx, "firefox: OOM reading exe.\n"); return p; }
    if (KVFS::ReadFile("/apps/firefox/firefox", image, (uint32_t)fsz) != fsz) {
        KernelHeap::Free(image);
        p = sappend(out, p, mx, "firefox: read of exe failed.\n");
        return p;
    }

    // this unpacks the xkeyboard-config tree so gtk and gecko can build a keymap at
    // wl_seat init. it goes under /apps/firefox and XKB_CONFIG_ROOT points there.
    {
        uint32_t xkb_len = 0;
        const uint8_t* xkb = ff_asset("XKB     TAR", _binary_kurono_xkb_start, _binary_kurono_xkb_end, &xkb_len);
        bool xok = xkb && PackageManager::ExtractTar((const char*)xkb, (int)xkb_len, "/apps/firefox");
        SerialLogger::Log("[ffxkb] len="); SerialLogger::LogDec(xkb_len);
        SerialLogger::Log(" extract="); SerialLogger::LogDec(xok ? 1 : 0);
        SerialLogger::Log(" evdev="); SerialLogger::LogDec(KVFS::Exists("/apps/firefox/xkb/rules/evdev") ? 1 : 0);
        SerialLogger::Log("\r\n");
        if (xok) p = sappend(out, p, mx, "firefox: unpacked xkeyboard-config data.\n");
        KAsset::Release("XKB     TAR");
        if (!KVFS::Exists("/apps/firefox/xkb/rules/evdev")) {   // gdk aborts without it: exit 139 and no word
            KernelHeap::Free(image);
            p = sappend(out, p, mx, "firefox: XKB.TAR (keyboard data) could not be read from the KURONO partition.\n");
            return p;
        }
    }

    // unpack the embedded DejaVu TTFs into /system/fonts (fontconfig's primary
    // <dir>, where it definitely scans) so gecko finds a usable default font and
    // does not abort with zero font families. mirrors the xkb unpack above.
    // assets_fonts.tar is gitignored, so a clean clone links without the blob;
    // the weak symbols are then null and there is nothing to unpack.
    {
        uint32_t fonts_len = 0;
        const uint8_t* fonts = ff_asset("FONTS   TAR", _binary_kurono_fonts_start, _binary_kurono_fonts_end, &fonts_len);
        bool fok = fonts && PackageManager::ExtractTar((const char*)fonts, (int)fonts_len, "/system/fonts");
        SerialLogger::Log("[fffont] len="); SerialLogger::LogDec(fonts_len);
        SerialLogger::Log(" extract="); SerialLogger::LogDec(fok ? 1 : 0);
        SerialLogger::Log(" dejavu="); SerialLogger::LogDec(KVFS::Exists("/system/fonts/DejaVuSans.ttf") ? 1 : 0);
        SerialLogger::Log("\r\n");
        if (fok) p = sappend(out, p, mx, "firefox: unpacked DejaVu fonts.\n");
        KAsset::Release("FONTS   TAR");
        EmojiKernel::PublishForFirefox();   // colour emoji and symbols for gecko
    }

    // write the icu data where ICU_DATA (envp below) points. the package ships
    // only alpine's stub libicudata, so without this u_init fails and gecko
    // MOZ_CRASHes in JS init ("ICU4CLibrary::Initialize() failed"). the file
    // borrows the embedded bytes rather than copying 3 MB.
    {
        bool iok = KAsset::EnsureVfsFile("/apps/firefox/icudt78l.dat", "ICUDT   DAT",
                                         _binary_kurono_icudt_start, _binary_kurono_icudt_end);
        SerialLogger::Log("[fficu] len=");
        SerialLogger::LogDec((int)KAsset::Size("ICUDT   DAT", _binary_kurono_icudt_start, _binary_kurono_icudt_end));
        SerialLogger::Log(" ok="); SerialLogger::LogDec(iok ? 1 : 0);
        SerialLogger::Log("\r\n");
    }

    // replace the package's gdk-pixbuf 2.44 with the embedded 2.42. 2.44 sends
    // every decode through glycin, which this package stubs out, so no png
    // loads and gtk aborts on its first icon ("Unrecognized image file
    // format"). 2.42 decodes png/jpeg itself. done every launch, since a
    // reinstall or restore brings the package copy back.
    if (KVFS::Exists("/apps/firefox/lib/libgdk_pixbuf-2.0.so.0")) {
        uint32_t pb_len = 0;
        const uint8_t* pb = ff_asset("PIXBUF  SO ", _binary_kurono_pixbuf_start, _binary_kurono_pixbuf_end, &pb_len);
        int r = pb ? KVFS::WriteFileStatic("/apps/firefox/lib/libgdk_pixbuf-2.0.so.0", pb, pb_len) : -1;
        SerialLogger::Log("[ffpixbuf] len="); SerialLogger::LogDec((int)pb_len);
        SerialLogger::Log(" ok="); SerialLogger::LogDec(r == 0 ? 1 : 0);
        SerialLogger::Log("\r\n");
    }

    // the mime database gio reads from $XDG_DATA_DIRS/mime (envp below).
    {
        KVFS::Mkdirs("/apps/firefox/share/mime");
        int a = KVFS::WriteFile("/apps/firefox/share/mime/magic", kMimeMagic, sizeof(kMimeMagic));
        int b = KVFS::WriteFile("/apps/firefox/share/mime/globs2", kMimeGlobs2, sizeof(kMimeGlobs2) - 1);
        SerialLogger::Log("[ffmime] ok="); SerialLogger::LogDec(a == 0 && b == 0 ? 1 : 0);
        SerialLogger::Log("\r\n");
    }

    // gsettings schemas for gtk's file chooser (see kGSchemasCompiled).
    {
        KVFS::Mkdirs("/apps/firefox/share/glib-2.0/schemas");
        int g = KVFS::WriteFile("/apps/firefox/share/glib-2.0/schemas/gschemas.compiled",
                                kGSchemasCompiled, sizeof(kGSchemasCompiled));
        SerialLogger::Log("[ffschemas] ok="); SerialLogger::LogDec(g == 0 ? 1 : 0);
        SerialLogger::Log("\r\n");
    }

    // unpack the embedded nss runtime libs (libsqlite3.so.0) into /apps/firefox/lib, the
    // loader's second search dir, so libsoftokn3.so's DT_NEEDED resolves and NSS can
    // initialize. this runs every launch.
    {
        uint32_t nl_len = 0;
        const uint8_t* nl = ff_asset("NSSLIB  TAR", _binary_kurono_nsslibs_start, _binary_kurono_nsslibs_end, &nl_len);
        bool nok = nl && ff_unpack_nss(nl, nl_len);
        SerialLogger::Log("[ffnss] len="); SerialLogger::LogDec(nl_len);
        SerialLogger::Log(" extract="); SerialLogger::LogDec(nok ? 1 : 0);
        SerialLogger::Log(" sqlite="); SerialLogger::LogDec(KVFS::Exists("/apps/firefox/lib/libsqlite3.so.0") ? 1 : 0);
        SerialLogger::Log("\r\n");
        if (nok) p = sappend(out, p, mx, "firefox: unpacked NSS runtime libs.\n");
        KAsset::Release("NSSLIB  TAR");
    }

    // in /system/lib, so a new firefox package keeps them. kurono.ffcodecs=0 leaves them out.
    if (g_ff_codecs) {
        bool c = KAsset::EnsureVfsFile("/system/lib/libavutil.so.57", "FFAVU   SO ", _binary_ffavu_so_start, _binary_ffavu_so_end) &&
                 KAsset::EnsureVfsFile("/system/lib/libavcodec.so.59", "FFAVC   SO ", _binary_ffavc_so_start, _binary_ffavc_so_end);
        SerialLogger::Log(c ? "[ffcodecs] h264 hevc aac mp3 ready\r\n" : "[ffcodecs] no FFAVC.SO / FFAVU.SO on the Kurono partition\r\n");
    }

    // pin gecko's compositor into the parent process (software webrender) and
    // run content in-process, via the autoconfig mechanism so no profile dir is
    // needed. without this the parent spawns a gpu process + content process and
    // blocks forever on their ipc (gl is stubbed) before ever mapping its
    // toplevel window, so the wayland handshake completes but no window shows.
    {
        KVFS::Mkdirs("/apps/firefox/defaults/pref");
        const char* ac =
            "pref(\"general.config.filename\", \"firefox.cfg\");\n"
            "pref(\"general.config.obscure_value\", 0);\n"
            "pref(\"general.config.sandbox_enabled\", false);\n";
        KVFS::WriteFile("/apps/firefox/defaults/pref/autoconfig.js", ac, (uint32_t)__builtin_strlen(ac));
        const char* cfg =
            "//\n"
            "lockPref(\"layers.gpu-process.enabled\", false);\n"
            "lockPref(\"gfx.webrender.software\", true);\n"
            // homepage is firefox's own start page (about:home).
            "lockPref(\"browser.startup.homepage\", \"about:home\");\n"
            "lockPref(\"browser.startup.page\", 1);\n"
            // firefox null-write MOZ_CRASH at page-load symbolized into the
            // dom/media/webcodecs ImageTrack init; disable webcodecs + related media so
            // that path is skipped for a plain page render.
            "lockPref(\"dom.media.webcodecs.enabled\", false);\n"
            "lockPref(\"dom.media.webcodecs.image.enabled\", false);\n"
            "lockPref(\"image.webp.enabled\", false);\n"
            // firefox 140 is WebRender-only, so this forces it on so the software backend
            // starts even when glxtest marked the gpu unusable.
            "lockPref(\"gfx.webrender.force-enabled\", true);\n"
            "lockPref(\"gfx.webrender.all\", true);\n"
            // this forces single-threaded software WebRender so the render thread rasters the glyphs.
            "lockPref(\"gfx.webrender.multithreading\", false);\n"
            "lockPref(\"gfx.webrender.enable-low-priority-pool\", false);\n"
            // disables remote content startup: SW-WR content runs over raw futex through the
            // rayon WRWorker pool, and the kernel futex lost-wake race is not fixed yet.
            "lockPref(\"browser.tabs.remote.autostart\", false);\n"
            "lockPref(\"fission.autostart\", false);\n"
            // the network works but the document never paints into the browser content area.
            // this forces the top-level content active and never throttled.
            "lockPref(\"layout.testing.top-level-always-active\", true);\n"
            "lockPref(\"dom.suspend_inactive.enabled\", false);\n"
            "lockPref(\"dom.min_background_timeout_value\", 4);\n"
            "lockPref(\"gfx.display.max-frame-rate\", 60);\n"
            // chrome composites but the web content stays blank even when loading is complete.
            // this sets the initial paint delay to 0 and uses a timer-driven refresh driver.
            "lockPref(\"nglayout.initialpaint.delay\", 0);\n"
            "lockPref(\"nglayout.initialpaint.delay_in_oopif\", 0);\n"
            "lockPref(\"layout.frame_rate\", 60);\n"
            // the content presShell paints but the committed wl buffer stays white because the
            // async-scroll displayport is empty. this disables APZ so content paints its real rect.
            "lockPref(\"layers.async-pan-zoom.enabled\", false);\n"
            "lockPref(\"apz.allow_zooming\", false);\n"
            // the content paints but its pixels never reach the committed wl buffer because
            // partial present only re-renders changed regions. this forces a full-frame present.
            "lockPref(\"gfx.webrender.max-partial-present-rects\", 0);\n"
            "lockPref(\"gfx.partialpresent.force\", 0);\n"
            "lockPref(\"layout.display-list.retain\", false);\n"
            // this keeps focusmanager.testmode true, because turning it off crashed firefox during startup.
            "lockPref(\"focusmanager.testmode\", true);\n"
            // turn off the HTTP disk cache, so pages are fetched again on each boot.
            "lockPref(\"browser.cache.disk.enable\", false);\n"
            "lockPref(\"browser.cache.memory.enable\", false);\n"
            "lockPref(\"network.http.use-cache\", false);\n"
            // turn off session restore after a crash. Boots that end with kill -9 make firefox think
            // it crashed, and it would restore the saved /kurono/ tab over the homepage. Disabling crash
            // restore lets the fresh homepage load.
            "lockPref(\"browser.sessionstore.resume_from_crash\", false);\n"
            "lockPref(\"browser.sessionstore.max_resumed_crashes\", 0);\n"
            // the tab gets the full response but readyState stays loading with no body, because
            // the html5 parser parses zero bytes on its background thread. this forces the main thread.
            "lockPref(\"html5.offmainthread\", false);\n"
            // with more than one styling thread the rayon style pool deadlocked during layout
            // startup. this limits styling to one thread.
            "lockPref(\"layout.css.stylo-threads\", 1);\n"
            // this kills every helper child so the parent never blocks on child ipc, and draws
            // its own window buttons because gtk's never appear.
            "defaultPref(\"browser.tabs.inTitlebar\", 0);\n"
            "lockPref(\"media.rdd-process.enabled\", false);\n"
            "lockPref(\"network.process.enabled\", false);\n"
            "lockPref(\"media.utility-process.enabled\", false);\n"
            // with rdd and utility off, PDMFactory::CreateContentPDMs only starts the
            // in-process decoders (ffvpx, ffmpeg, agnostic) when this is true, and on
            // linux it defaults false: a build with the sandbox compiled in then has
            // no decoder at all and canPlayType says "" to everything.
            "lockPref(\"media.allow-audio-non-utility\", true);\n"
            // this keeps cubeb in the content process because the audioipc stream to the parent
            // never started. kurono.ffaudioipc=1 puts audioipc back.
            "lockPref(\"media.cubeb.sandbox\", false);\n"
            // kurono exposes audio only through its pulse server (no ALSA
            // /dev/snd), so make the Rust pulse client the backend.
            "lockPref(\"media.cubeb.backend\", \"pulse-rust\");\n"
            // opaque-response-blocking's JS validator starts a utility child on first load, and
            // its fork makes parent pages copy-on-write while threads run. this turns it off.
            "lockPref(\"browser.opaqueResponseBlocking.javascriptValidator\", false);\n"
            // the fork server is another child process launch, and this system cannot start a new
            // program that way. launch blocks the main thread forever, so the pref disables it.
            "lockPref(\"dom.ipc.forkserver.enable\", false);\n"
            "lockPref(\"dom.ipc.processCount\", 1);\n"
            "lockPref(\"dom.ipc.processPrelaunch.enabled\", false);\n"
            "lockPref(\"dom.ipc.keepProcessesAlive.web\", 0);\n"
            "lockPref(\"toolkit.telemetry.enabled\", false);\n"
            "lockPref(\"datareporting.policy.dataSubmissionEnabled\", false);\n"
            "lockPref(\"browser.contentblocking.database.enabled\", false);\n"
            "lockPref(\"extensions.webextensions.remote\", false);\n"
            // kurono's in-kernel d-bus has no org.freedesktop.portal.* service; firefox's
            // nsLookAndFeel sync ReadAll to portal.Settings (theme) never returns -> chrome
            // stalls after nsWindow::Create, before Show. skip the portal so firefox uses its
            // built-in defaults instead of a sync d-bus roundtrip that hangs.
            "lockPref(\"widget.use-xdg-desktop-portal.settings\", 0);\n"
            "lockPref(\"widget.use-xdg-desktop-portal.file-picker\", 0);\n"
            "lockPref(\"widget.use-xdg-desktop-portal.mime-handler\", 0);\n"
            "lockPref(\"widget.use-xdg-desktop-portal.location\", 0);\n"
            "lockPref(\"widget.use-xdg-desktop-portal.open-uri\", 0);\n"
            // Kurono's compositor blits wl_shm only, so force dmabuf and vaapi off and keep the
            // graphics path in pure-shm software. otherwise firefox waits on a gbm dmabuf buffer
            // allocation the stub gbm device cannot complete.
            "lockPref(\"widget.dmabuf.force-enabled\", false);\n"
            "lockPref(\"media.ffmpeg.vaapi.enabled\", false);\n"
            // no pipewire or portal here: cameras are /dev/video*, but screen
            // capture goes through the pipewire portal (kcastd)
            "lockPref(\"media.webrtc.camera.allow-pipewire\", false);\n"
            "lockPref(\"media.webrtc.capture.allow-pipewire\", true);\n"
            // webrtc networking runs in the parent: the socket process is disabled
            "lockPref(\"media.peerconnection.mtransport_process\", false);\n"
            "lockPref(\"media.hardware-video-decoding.enabled\", false);\n"
            // route chrome-context console + dump() to stderr -> serial so a js-level startup
            // stall is visible: the main thread spins in js/gc after nsWindow::Create with no
            // c++ module log to show why.
            "lockPref(\"browser.dom.window.dump.enabled\", true);\n"
            "lockPref(\"devtools.console.stdout.chrome\", true);\n"
            // firefox's http/3 is turned off.
            "lockPref(\"network.http.http3.enable\", false);\n"
            "lockPref(\"network.dns.disableIPv6\", true);\n"
            "lockPref(\"network.http.max-connections\", 8);\n"
            "lockPref(\"network.http.max-persistent-connections-per-server\", 2);\n"
            "lockPref(\"network.connectivity-service.enabled\", false);\n"
            "lockPref(\"network.captive-portal-service.enabled\", false);\n"
            "lockPref(\"network.dns.disablePrefetch\", true);\n"
            "lockPref(\"network.prefetch-next\", false);\n"
            // disables the baseline jit. new tabs compile fresh jit code that faults in the jit
            // reservation, so interpreter-only is slower but does not crash.
            "lockPref(\"javascript.options.baselinejit\", false);\n"
            // revert ion. with it on, the browser reached the window then faulted on a null write
            // from jit code itself. the tlb flush was already correct, so this is code generation.
            "lockPref(\"javascript.options.ion\", false);\n"
            // disable the native regexp jit too. with the other compilers off it was the last
            // path emitting native code, and searches faulted the same way. force the bytecode
            // regexp engine.
            "lockPref(\"javascript.options.native_regexp\", false);\n"
            // disable the baseline interpreter. even with all jit compilers off, its generated
            // interpreter loop was still written into the jit reservation and faulted at the same
            // address. this forces the pure bytecode interpreter.
            "lockPref(\"javascript.options.blinterp\", false);\n"
            "lockPref(\"javascript.options.asmjs\", false);\n"
            "lockPref(\"javascript.options.wasm\", false);\n"
            "lockPref(\"javascript.options.wasm_baselinejit\", false);\n"
            "lockPref(\"javascript.options.wasm_optimizingjit\", false);\n"
            // the chrome-startup stall is a GC/allocator mprotect spin: the vmm probe saw
            // ONLY nx-set DATA protects (0 exec) on a 2MB stride = jemalloc/gc empty-chunk
            // decommit+recommit thrash on kurono. keep empty chunks committed + drop the
            // compacting gc so it stops mprotect-churning; mem.log dumps each gc to stderr
            // (-> serial) to confirm whether it's thrashing and why.
            "lockPref(\"javascript.options.mem.gc_compacting\", false);\n"
            "lockPref(\"javascript.options.mem.gc_max_empty_chunk_count\", 10000);\n"
            "lockPref(\"javascript.options.mem.gc_min_empty_chunk_count\", 10000);\n"
            // turn off gc logging. it sent every gc to serial, and with frequent startup
            // collections that starved the scheduler. the boot cost was gc work, not memory protection.
            "lockPref(\"javascript.options.mem.log\", false);\n"
            // disable generational and incremental gc. generational made every allocation a
            // tenured chunk, and startup stalled waiting on the background allocator thread. the
            // non-generational path progressed to the window, so keep them off.
            "lockPref(\"javascript.options.mem.gc_incremental\", false);\n"
            "lockPref(\"javascript.options.mem.gc_generational\", false);\n"
            // enable gecko logging through prefs, and disable the verbose debug modules. they
            // formatted each line to the slow serial console and throttled startup, even to
            // /dev/null. the built-in markers give the launch trace.
            "lockPref(\"logging.config.LOG_FILE\", \"/dev/null\");\n"
            "lockPref(\"logging.config.sync\", true);\n"
            // disable the font and cmap logging modules. one of them has a buffer size underflow
            // when dumped, and a long font name overwrites the stack and kills the paint thread.
            "lockPref(\"logging.cmapdata\", 0);\n"
            "lockPref(\"logging.fontlist\", 0);\n"
            "lockPref(\"logging.fontinit\", 0);\n"
            "lockPref(\"logging.textrun\", 0);\n"
            "lockPref(\"logging.textrunui\", 0);\n"
            "lockPref(\"logging.textperf\", 0);\n"
            // disable cubeb logging. with it on, cubeb starts a logger thread that is destroyed
            // while still joinable when firefox exits before media shutdown, which aborts.
            "lockPref(\"logging.cubeb\", 0);\n"
            // network.online is true so offline pages still work; remote startup services are
            // disabled elsewhere because they retry in tight loops and starve the compositor.
            "lockPref(\"network.online\", true);\n"
            "lockPref(\"browser.region.update.enabled\", false);\n"
            "lockPref(\"browser.region.network.url\", \"\");\n"
            "lockPref(\"services.settings.server\", \"\");\n"
            "lockPref(\"app.normandy.enabled\", false);\n"
            "lockPref(\"app.normandy.api_url\", \"\");\n"
            "lockPref(\"app.update.enabled\", false);\n"
            "lockPref(\"browser.safebrowsing.malware.enabled\", false);\n"
            "lockPref(\"browser.safebrowsing.phishing.enabled\", false);\n"
            "lockPref(\"browser.safebrowsing.downloads.enabled\", false);\n"
            "lockPref(\"browser.safebrowsing.blockedURIs.enabled\", false);\n"
            "lockPref(\"network.connectivity-service.enabled\", false);\n"
            "lockPref(\"captivedetect.canonicalURL\", \"\");\n"
            "lockPref(\"network.captive-portal-service.enabled\", false);\n"
            "lockPref(\"datareporting.healthreport.uploadEnabled\", false);\n"
            "lockPref(\"toolkit.telemetry.server\", \"\");\n"
            "lockPref(\"browser.newtabpage.activity-stream.feeds.telemetry\", false);\n"
            "lockPref(\"browser.newtabpage.activity-stream.telemetry\", false);\n"
            "lockPref(\"browser.discovery.enabled\", false);\n"
            "lockPref(\"browser.ping-centre.telemetry\", false);\n"
            "lockPref(\"extensions.getAddons.cache.enabled\", false);\n"
            "lockPref(\"extensions.systemAddon.update.enabled\", false);\n"
            "lockPref(\"media.gmp-provider.enabled\", false);\n"
            "lockPref(\"network.trr.mode\", 5);\n"
            "lockPref(\"dom.push.enabled\", false);\n"
            "lockPref(\"browser.contentblocking.report.hide_vpn_banner\", true);\n"
            // skip session restore and about:welcome. do not re-lock browser.startup.homepage or
            // .page here: a later lockPref silently wins, and a second about:blank/page=0 pair would
            // override the homepage and page=1 set earlier in this cfg.
            "lockPref(\"browser.aboutwelcome.enabled\", false);\n"
            "lockPref(\"browser.sessionstore.resume_from_crash\", false);\n"
            "lockPref(\"browser.shell.checkDefaultBrowser\", false);\n"
            // Firefox's own Ctrl+Q warning asks "Close window and quit Firefox?" and waits,
            // looking like a hung quit. Ctrl+Q quits directly in Kurono.
            "lockPref(\"browser.warnOnQuitShortcut\", false);\n"
            "lockPref(\"browser.dom.window.dump.enabled\", true);\n";
        {
            static char cfgbuf[24576];   // the cfg literal is ~10-16kb; headroom for the jit overrides
            int o = 0;
            for (const char* s = cfg; *s && o < (int)sizeof(cfgbuf) - 1; ) cfgbuf[o++] = *s++;
            // a boot switch to choose jit levels. kurono.ffjit=1 enables the interpreter, and 2 also
            // enables baseline and native regexp.
            int jl = KuronoShell::GetFirefoxJit();
            if (jl >= 1) {
                const char* j1 = "lockPref(\"javascript.options.blinterp\", true);\n";
                for (const char* s = j1; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
            }
            if (jl >= 2) {
                const char* j2 =
                    "lockPref(\"javascript.options.baselinejit\", true);\n"
                    "lockPref(\"javascript.options.native_regexp\", true);\n";
                for (const char* s = j2; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
            }
            if (jl >= 3) {   // level 3: + ion; level 4: + wasm and asm.js
                const char* j3 = "lockPref(\"javascript.options.ion\", true);\n";
                for (const char* s = j3; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
            }
            if (jl >= 4) {
                const char* j4 =
                    "lockPref(\"javascript.options.asmjs\", true);\n"
                    "lockPref(\"javascript.options.wasm\", true);\n"
                    "lockPref(\"javascript.options.wasm_baselinejit\", true);\n"
                    "lockPref(\"javascript.options.wasm_optimizingjit\", true);\n";
                for (const char* s = j4; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
            }
            if (g_ff_httplog[0]) {
                // request trace: chrome js in the cfg watches the parent's http observer
                // topics and dumps one stderr line per stage for every url containing
                // the boot value: open, headers out, connect, response (status, length)
                // and stop (ms since open). says where a request stalls without
                // MOZ_LOG, which goes to /dev/null here.
                const char* h1 =
                    "try{var KHF=\"";
                const char* h2 =
                    "\";var KOS=Components.classes[\"@mozilla.org/observer-service;1\"].getService(Components.interfaces.nsIObserverService);"
                    "var KT0=new WeakMap();"
                    "var kob={observe:function(s,t,d){try{var c=s.QueryInterface(Components.interfaces.nsIChannel);var u=c.URI.spec;"
                    "if(u.indexOf(KHF)<0)return;var x=\"\";var n=Date.now();if(t==\"http-on-opening-request\")KT0.set(s,n);"
                    "try{var h=s.QueryInterface(Components.interfaces.nsIHttpChannel);if(t==\"http-on-examine-response\"||t==\"http-on-stop-request\")x=\" st=\"+h.responseStatus+\" len=\"+c.contentLength;}catch(e){}"
                    "if(KT0.has(s))x+=\" ms=\"+(n-KT0.get(s));"
                    "dump(\"[khttp] \"+t.replace(\"http-on-\",\"\")+\" \"+u.substring(0,140)+x+\"\\n\");}catch(e){}}};"
                    "[\"http-on-opening-request\",\"http-on-before-connect\",\"http-on-examine-response\",\"http-on-stop-request\",\"http-on-failed-opening-request\"].forEach(function(t){KOS.addObserver(kob,t,false);});"
                    "}catch(e){dump(\"[khttp] err \"+e+\"\\n\");}\n";
                for (const char* s = h1; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
                for (const char* s = g_ff_httplog; *s && o < (int)sizeof(cfgbuf) - 1; s++)
                    if (*s != '"' && *s != '\\') cfgbuf[o++] = *s;
                for (const char* s = h2; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
            }
            {   // a later lockPref wins
                auto add = [&](int bit, const char* s) {
                    if (g_ff_brake & bit) return;
                    for (; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
                };
                // /tmp is not saved, so the cache does not make KURONO.KFS saves heavy
                add(1, "lockPref(\"browser.cache.memory.enable\", true);\n"
                       "lockPref(\"network.http.use-cache\", true);\n"
                       "lockPref(\"browser.cache.disk.enable\", true);\n"
                       "lockPref(\"browser.cache.disk.parent_directory\", \"/tmp/ff-cache\");\n"
                       "lockPref(\"browser.cache.disk.smart_size.enabled\", false);\n"
                       "lockPref(\"browser.cache.disk.capacity\", 65536);\n");
                add(2, "lockPref(\"network.http.max-connections\", 900);\n"
                       "lockPref(\"network.http.max-persistent-connections-per-server\", 6);\n"
                       "lockPref(\"network.dns.disablePrefetch\", false);\n"
                       "lockPref(\"network.prefetch-next\", true);\n");
                add(4, "lockPref(\"javascript.options.mem.gc_generational\", true);\n"
                       "lockPref(\"javascript.options.mem.gc_incremental\", true);\n"
                       "lockPref(\"javascript.options.mem.gc_compacting\", true);\n"
                       "lockPref(\"javascript.options.mem.gc_max_empty_chunk_count\", 30);\n"
                       "lockPref(\"javascript.options.mem.gc_min_empty_chunk_count\", 1);\n");
                add(8, "lockPref(\"gfx.webrender.multithreading\", true);\n"
                       "lockPref(\"gfx.webrender.enable-low-priority-pool\", true);\n");
                add(16, "lockPref(\"layout.css.stylo-threads\", -1);\n"
                        "lockPref(\"html5.offmainthread\", true);\n"
                        "lockPref(\"layout.display-list.retain\", true);\n"
                        "lockPref(\"layers.async-pan-zoom.enabled\", true);\n"
                        "lockPref(\"apz.allow_zooming\", true);\n"
                        "lockPref(\"gfx.webrender.max-partial-present-rects\", 1);\n");
                if (!(g_ff_brake & 32)) {
                    int hz = (int)FramePacer::PanelHz(); if (hz < 60) hz = 60;
                    char num[8]; int n = 0; for (int v = hz; v && n < 7; v /= 10) num[n++] = (char)('0' + v % 10);
                    char d[8]; for (int i = 0; i < n; i++) d[i] = num[n - 1 - i]; d[n] = 0;
                    add(32, "lockPref(\"layout.frame_rate\", "); add(32, d);
                    add(32, ");\nlockPref(\"gfx.display.max-frame-rate\", "); add(32, d); add(32, ");\n");
                }
                add(128, "lockPref(\"focusmanager.testmode\", false);\n");
            }
            if (g_ff_prefs[0]) {
                // kurono.ffpref=NAME:VALUE[,NAME:VALUE...]: lockPref experiments from the
                // boot cmdline. VALUE true/false/an integer goes in bare, anything
                // else as a string. a later lockPref wins (prefcalls.js).
                const char* q = g_ff_prefs;
                while (*q) {
                    char name[96]; char val[96]; int nn = 0, vn = 0;
                    while (*q && *q != ':' && *q != ',' && nn < 95) name[nn++] = *q++;
                    name[nn] = 0;
                    if (*q == ':') q++;
                    while (*q && *q != ',' && vn < 95) val[vn++] = *q++;
                    val[vn] = 0;
                    if (*q == ',') q++;
                    if (!nn || !vn) continue;
                    bool bare = (!__builtin_memcmp(val, "true", 5) || !__builtin_memcmp(val, "false", 6));
                    if (!bare) { bare = true; for (int i = 0; i < vn; i++) if (!((val[i] >= '0' && val[i] <= '9') || (i == 0 && val[i] == '-'))) bare = false; }
                    const char* parts[5] = { "lockPref(\"", name, bare ? "\", " : "\", \"", val, bare ? ");\n" : "\");\n" };
                    for (int k = 0; k < 5; k++)
                        for (const char* s = parts[k]; *s && o < (int)sizeof(cfgbuf) - 1; s++)
                            if ((k != 1 && k != 3) || (*s != '"' && *s != '\\')) cfgbuf[o++] = *s;
                }
            }
            if (g_ff_audioipc) {
                const char* ai = "lockPref(\"media.cubeb.sandbox\", true);\n";
                for (const char* s = ai; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
            }
            if (!g_ff_inproc_dec) {   // a later lockPref wins (prefcalls.js unlocks first)
                const char* nd = "lockPref(\"media.allow-audio-non-utility\", false);\n";
                for (const char* s = nd; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
            }
            {   // files and links opened from kurono arrive here as new tabs (kui_launch.cpp)
                const char* op =
                    "try{var KOT=Components.classes[\"@mozilla.org/timer;1\"].createInstance(Components.interfaces.nsITimer);"
                    "KOT.initWithCallback({notify:async function(){try{var f=\"/tmp/kurono-ff-open\";"
                    "var w=Services.wm.getMostRecentWindow(\"navigator:browser\");"
                    "if(!w||!w.gBrowserInit||!w.gBrowserInit.delayedStartupFinished)return;"
                    "var IOU=w.IOUtils;if(!await IOU.exists(f))return;"   // the autoconfig scope itself has no IOUtils
                    "var t=await IOU.readUTF8(f);await IOU.remove(f);"
                    "for(var u of t.split(\"\\n\"))if(u)w.openTrustedLinkIn(u,\"tab\");w.focus();"
                    "}catch(e){dump(\"[kopen] \"+e+\"\\n\");}}},700,Components.interfaces.nsITimer.TYPE_REPEATING_SLACK);"
                    "}catch(e){dump(\"[kopen] \"+e+\"\\n\");}\n";
                for (const char* s = op; *s && o < (int)sizeof(cfgbuf) - 1; s++) cfgbuf[o++] = *s;
            }
            cfgbuf[o] = 0;
            KVFS::WriteFile("/apps/firefox/firefox.cfg", cfgbuf, (uint32_t)o);
            if (jl > 0) {
                SerialLogger::Log("[ffcfg] jit level=");
                SerialLogger::LogDec(jl);
                SerialLogger::Log(" (blinterp");
                if (jl >= 2) SerialLogger::Log("+baseline+regexp");
                SerialLogger::Log(")\r\n");
            }
        }
        SerialLogger::Log("[ffcfg] wrote autoconfig (all helper child procs disabled)\r\n");
    }

    Process* proc = Scheduler::CreateUserProcess("firefox", 0, 1);
    if (!proc) { KernelHeap::Free(image); p = sappend(out, p, mx, "firefox: CreateUserProcess failed.\n"); return p; }

    // create and seed the profile through the default profile mechanism, not the profile
    // argument. the argument calls realpath and pushes early startup into a deadlock on
    // this system. the default path selects Profile0 directly.
    const char* prof_dirs[] = {
        "/home/user/.mozilla",
        "/home/user/.mozilla/firefox",
        "/home/user/.mozilla/firefox/kurono.default",
        "/home/user/.cache",
        "/home/user/.cache/mozilla",
        "/home/user/.cache/mozilla/firefox",
        "/home/user/.cache/mozilla/firefox/kurono.default",
        // standard profile subdirs firefox's startup workers (IOUtils / PromiseWorker
        // / places / storage) enumerate at chrome load. a missing one throws an
        // uncaught "I/O error NotFound" that breaks the awaiting promise chain, so
        // browser.xhtml never finishes and the toplevel paints black. create them all
        // up front so the chrome init completes.
        "/home/user/.mozilla/firefox/kurono.default/thumbnails",
        "/home/user/.mozilla/firefox/kurono.default/sessionstore-backups",
        "/home/user/.mozilla/firefox/kurono.default/bookmarkbackups",
        "/home/user/.mozilla/firefox/kurono.default/crashes",
        "/home/user/.mozilla/firefox/kurono.default/crashes/events",
        "/home/user/.mozilla/firefox/kurono.default/minidumps",
        "/home/user/.mozilla/firefox/kurono.default/saved-telemetry-pings",
        "/home/user/.mozilla/firefox/kurono.default/datareporting",
        "/home/user/.mozilla/firefox/kurono.default/security_state",
        "/home/user/.mozilla/firefox/kurono.default/settings",
        "/home/user/.mozilla/firefox/kurono.default/storage",
        "/home/user/.mozilla/firefox/kurono.default/storage/default",
        "/home/user/.mozilla/firefox/kurono.default/storage/permanent",
        "/home/user/.mozilla/firefox/kurono.default/storage/temporary",
        "/home/user/.mozilla/firefox/kurono.default/storage/to-be-removed",
        "/home/user/.cache/mozilla/firefox/kurono.default/startupCache",
        "/home/user/.cache/mozilla/firefox/kurono.default/cache2",
        "/home/user/.cache/mozilla/firefox/kurono.default/cache2/entries",
        nullptr
    };
    for (int i = 0; prof_dirs[i]; i++) { KVFS::Mkdirs(ffp(prof_dirs[i])); KVFS::Chown(ffp(prof_dirs[i]), 1000, 1000); }

    // gtk settings for the browser. with no settings daemon the screen dpi is unset, so
    // chrome text computed to a negative size and never painted. gtk falls back to this ini.
    {
        const char* gtkini =
            "[Settings]\n"
            "gtk-font-name = Sans 10\n"
            "gtk-xft-dpi = 98304\n"
            "gtk-xft-antialias = 1\n"
            "gtk-xft-hinting = 1\n"
            "gtk-enable-primary-paste = 1\n";   // middle click pastes the selection
        // every location this bundled gtk could read: user config (HOME=
        // /home/user, no XDG_CONFIG_HOME override) + the sysconfdir candidates
        // (its module paths resolve under /system, and kvfs also carries a
        // plain /etc).
        const char* gtk_ini_dirs[] = { "/home/user/.config/gtk-3.0",
                                       "/etc/gtk-3.0",
                                       "/system/etc/gtk-3.0", nullptr };
        for (int gi = 0; gtk_ini_dirs[gi]; gi++) {
            char pth[96];
            KVFS::Mkdirs(gtk_ini_dirs[gi]);
            int n = 0; const char* d = gtk_ini_dirs[gi];
            while (d[n] && n < 80) { pth[n] = d[n]; n++; }
            const char* tail = "/settings.ini";
            for (int k = 0; tail[k] && n < 95; k++) pth[n++] = tail[k];
            pth[n] = 0;
            KVFS::WriteFile(pth, gtkini, (uint32_t)__builtin_strlen(gtkini));
        }
        KVFS::Chown("/home/user/.config/gtk-3.0", 1000, 1000);
        // also pin the chrome font through userChrome.css, in case gtk does not load the ini.
        // the system font path computed a negative pixel size and chrome text never painted.
        KVFS::Mkdirs(ffp("/home/user/.mozilla/firefox/kurono.default/chrome"));
        const char* uchrome =
            "* {\n"
            "  font-size: 13px !important;\n"
            "  font-family: \"DejaVu Sans\" !important;\n"
            "}\n"
            // kurono's wm titlebar provides the window controls; firefox's own
            // caption buttons would be a duplicate set.
            ".titlebar-buttonbox-container, .titlebar-spacer {\n"
            "  display: none !important;\n"
            "}\n";
        KVFS::WriteFile(ffp("/home/user/.mozilla/firefox/kurono.default/chrome/userChrome.css"),
                        uchrome, (uint32_t)__builtin_strlen(uchrome));
        KVFS::Chown(ffp("/home/user/.mozilla/firefox/kurono.default/chrome"), 1000, 1000);
    }
    {
        const char* prefs =
            "user_pref(\"browser.shell.checkDefaultBrowser\", false);\n"
            "user_pref(\"middlemouse.paste\", true);\n"      // the selection pastes with the middle button
            // load the profile's chrome/userChrome.css (the chrome font-size pin).
            "user_pref(\"toolkit.legacyUserProfileCustomizations.stylesheets\", true);\n"
            "user_pref(\"browser.startup.homepage_override.mstone\", \"ignore\");\n"
            "user_pref(\"startup.homepage_welcome_url\", \"\");\n"
            "user_pref(\"startup.homepage_welcome_url.additional\", \"\");\n"
            "user_pref(\"browser.aboutwelcome.enabled\", false);\n"
            "user_pref(\"trailhead.firstrun.didSeeAboutWelcome\", true);\n"
            "user_pref(\"toolkit.startup.max_resumed_crashes\", -1);\n"
            "user_pref(\"browser.sessionstore.resume_from_crash\", false);\n"
            "user_pref(\"datareporting.policy.firstRunURL\", \"\");\n"
            // trim startup service dependencies that hard-fail on kurono and can
            // stall the chrome paint: a11y needs a dbus proxy (org.a11y.Bus, absent),
            // login-manager pulls in crypto-SDR/NSS softoken (ServiceManager::GetService
            // failure), places/thumbnails maintenance hammers IOUtils. disabling them
            // lets browser.xhtml finish loading and paint.
            "user_pref(\"accessibility.force_disabled\", 1);\n"
            "user_pref(\"signon.rememberSignons\", false);\n"
            "user_pref(\"signon.autofillForms\", false);\n"
            "user_pref(\"browser.pagethumbnails.capturing_disabled\", true);\n"
            "user_pref(\"browser.newtabpage.enabled\", false);\n"
            "user_pref(\"browser.newtabpage.activity-stream.feeds.telemetry\", false);\n"
            "user_pref(\"browser.newtabpage.activity-stream.telemetry\", false);\n"
            // page=1 opens the homepage on startup so firefox navigates instead of sitting on
            // about:blank. session restore and the crash-resume path are off so neither hijacks the
            // first window.
            "user_pref(\"browser.startup.page\", 1);\n"
            "user_pref(\"browser.sessionstore.resume_from_crash\", false);\n"
            "user_pref(\"browser.sessionstore.max_resumed_crashes\", 0);\n"
            "user_pref(\"browser.startup.couldRestoreSession.count\", 0);\n"
            "user_pref(\"toolkit.telemetry.enabled\", false);\n"
            "user_pref(\"toolkit.telemetry.unified\", false);\n"
            "user_pref(\"datareporting.healthreport.uploadEnabled\", false);\n"
            "user_pref(\"places.database.lastMaintenance\", 2000000000);\n";  // int32-safe
        KVFS::WriteFile(ffp("/home/user/.mozilla/firefox/kurono.default/prefs.js"),
                        prefs, (uint32_t)__builtin_strlen(prefs));
        KVFS::Chown(ffp("/home/user/.mozilla/firefox/kurono.default/prefs.js"), 1000, 1000);
        // profiles.ini: Profile0 is the relative, default profile.
        const char* pini =
            "[Install4F96D1932A9F858E]\n"
            "Default=kurono.default\n"
            "Locked=1\n"
            "\n"
            "[Profile0]\n"
            "Name=default\n"
            "IsRelative=1\n"
            "Path=kurono.default\n"
            "Default=1\n"
            "\n"
            "[General]\n"
            "StartWithLastProfile=1\n"
            "Version=2\n";
        KVFS::WriteFile("/home/user/.mozilla/firefox/profiles.ini",
                        ffp(pini), (uint32_t)__builtin_strlen(ffp(pini)));
        KVFS::Chown("/home/user/.mozilla/firefox/profiles.ini", 1000, 1000);
        // installs.ini: pin the install's default profile so gecko does not try to
        // create a fresh dedicated one.
        const char* iini =
            "[4F96D1932A9F858E]\n"
            "Default=kurono.default\n"
            "Locked=1\n";
        KVFS::WriteFile("/home/user/.mozilla/firefox/installs.ini",
                        ffp(iini), (uint32_t)__builtin_strlen(ffp(iini)));
        KVFS::Chown("/home/user/.mozilla/firefox/installs.ini", 1000, 1000);
    }
    // no url given: open firefox's own start page, in a vm or on bare metal.
    const char* real_url = url ? url : "about:home";

    const char* av[] = { "/apps/firefox/firefox", "-no-remote",
                         real_url, nullptr };
    const char* envp[] = {
        "HOME=/home/user", "USER=user",
        // /apps/firefox first: gecko's dependent libs (libxul.so etc.) live next
        // to the binary at the gre dir, system lib closure under lib/.
        "LD_LIBRARY_PATH=/apps/firefox:/apps/firefox/lib:/system/lib:/system/lib/kurono:/apps/lib",
        "XDG_RUNTIME_DIR=/system/run/user/1000",
        // gio finds the mime database written above under <dir>/mime.
        "XDG_DATA_DIRS=/apps/firefox/share",
        "WAYLAND_DISPLAY=wayland-0",
        // wayland session (webrtc screen capture through the portal)
        "XDG_SESSION_TYPE=wayland",
        // xkbcommon data root: we unpacked the xkeyboard-config tree here above,
        // so gdk builds its default keymap instead of aborting at seat init.
        "XKB_CONFIG_ROOT=/apps/firefox/xkb",
        // point gecko at kurono's in-kernel d-bus (dbus_server binds this path)
        // so it connects directly instead of fork+exec'ing dbus-launch, which
        // isn't installed and otherwise stalls startup.
        "DBUS_SESSION_BUS_ADDRESS=unix:path=/system/run/user/1000/bus",
        "MOZ_ENABLE_WAYLAND=1", "GDK_BACKEND=wayland",
        "LIBGL_ALWAYS_SOFTWARE=1", "DISPLAY=:0",
        "FONTCONFIG_PATH=/system/fonts",
        // force all gecko log modules off. default modules logged at debug level on the
        // cooperative scheduler, throttling startup near a halt. the phase markers are not
        // log-gated and still print.
        "MOZ_LOG=all:0",
        // send log output to /dev/null through the environment, because the environment is
        // read before the pref that applies too late. serial output costs milliseconds per
        // line and stalls startup.
        "MOZ_LOG_FILE=/dev/null",
        // point icu at the bundled data; the system library has no tables and startup aborts.
        "ICU_DATA=/apps/firefox",
        // point the cursor library at the bundled theme, or gdk fails an assertion at display init.
        "XCURSOR_PATH=/apps/firefox/icons",
        "XCURSOR_THEME=default",
        "XCURSOR_SIZE=24",
        "MOZ_DISABLE_RDD_SANDBOX=1", "MOZ_DISABLE_CONTENT_SANDBOX=1",
        "MOZ_CRASHREPORTER_DISABLE=1",
        // kurono runs the browser as the system uid (0) while $HOME is owned by
        // uid 1000; gecko's nsAppRunner refuses that mismatch ("Running ... as
        // root in a regular user's session is not supported") and exits 1. this
        // is gecko's official override for exactly that case.
        "MOZ_ALLOW_ROOT=1",
        // the compositor only presents shared memory buffers, so force firefox's software
        // webrender backend. forcing webrender on overrides the gpu blocklist, while forcing
        // it off leaves no compositor at all.
        "MOZ_WEBRENDER=1", "WEBRENDER_SOFTWARE=1", "MOZ_ACCELERATED=0",
        "MOZ_X11_EGL=0", "MOZ_DISABLE_GPU_SANDBOX=1",
        "GALLIUM_DRIVER=llvmpipe",
        // disable the fork server: content procs then spawn via plain fork+exec
        // (covered by the socketpair refcount fix) instead of the fork-server
        // SCM_RIGHTS+fork hop that the launch handshake deadlocks on.
        "MOZ_ENABLE_FORKSERVER=0",
        // force the socket process off. it is the only child process firefox still tries to
        // launch at startup, and its launch wedges the main thread.
        "MOZ_DISABLE_SOCKET_PROCESS=1",
        // the multi-process kill switch. firefox ignores the remote autostart pref and forces
        // a content process, which wedges startup. this variable turns it off so tabs render
        // in the parent.
        "MOZ_FORCE_DISABLE_E10S=1",
        // use the profiles.ini Profile0 (kurono.default, with our first-run-
        // suppressing prefs.js) directly instead of gecko's per-install
        // "dedicated" profile, which is a fresh random dir each boot that ignores
        // our seeded prefs.
        "MOZ_LEGACY_PROFILES=1",
        nullptr
    };
    // kurono.ffe10s=1: MOZ_FORCE_DISABLE_E10S=0, so firefox 140 starts its content process
    // (vfork + execve of itself, unix socketpair ipc, SCM_RIGHTS fd passing). off by default:
    // the kill switch above keeps every tab in the parent. test knob for the e10s ipc layer.
    if (g_ff_e10s) {
        for (int i = 0; envp[i]; i++)
            if (envp[i][0] == 'M' && envp[i][1] == 'O' && envp[i][2] == 'Z' && envp[i][3] == '_' &&
                envp[i][4] == 'F' && envp[i][5] == 'O' && envp[i][6] == 'R' && envp[i][7] == 'C' &&
                envp[i][8] == 'E' && envp[i][9] == '_' && envp[i][10] == 'D')   // MOZ_FORCE_DISABLE_E10S=1
                envp[i] = "MOZ_FORCE_DISABLE_E10S=0";
        SerialLogger::Log("[fftl] e10s ON (kurono.ffe10s=1)\r\n");
    }
    // kurono.fflog=SPEC (MOZ_LOG syntax, e.g. MediaSource:3,MediaDecoder:3): only
    // those modules, to stderr (the serial). the default all:0 + /dev/null stays
    // otherwise: each serial line is a ~8.7 ms uart wait, so keep SPEC narrow.
    if (g_ff_log[0]) {
        static char logenv[80];
        int lp = 0;
        for (const char* s = "MOZ_LOG="; *s; s++) logenv[lp++] = *s;
        for (const char* s = g_ff_log; *s && lp < (int)sizeof(logenv) - 1; s++) logenv[lp++] = *s;
        logenv[lp] = 0;
        auto same = [](const char* x, const char* y) { while (*x && *x == *y) { x++; y++; } return *x == *y; };
        for (int i = 0; envp[i]; i++) {
            if (same(envp[i], "MOZ_LOG=all:0")) envp[i] = logenv;
            else if (same(envp[i], "MOZ_LOG_FILE=/dev/null")) envp[i] = "KURONO_FFLOG=1";
        }
        SerialLogger::Log("[fftl] fflog: ");
        SerialLogger::Log(logenv);
        SerialLogger::Log("\r\n");
    }

    // the browser runs as an unprivileged uid, but the runtime directory is still owned by
    // root for the old root guard. libpulse refuses it, so sound never starts. give it to
    // the browser's uid; kurono.ffrunowner=0 keeps root.
    if (g_ff_run_owner) KVFS::Chown("/system/run/user/1000", 1000, 1000);

    uint64_t entry = 0, rsp = 0;
    SerialLogger::Log("[fftl] exec start (ExecPIE)\r\n");
    bool ok = LdKurono::ExecPIE(proc, image, (uint64_t)fsz, "/apps/firefox/firefox",
                                av, envp, 1000, 1000, &entry, &rsp);
    KernelHeap::Free(image);
    SerialLogger::Log(ok ? "[fftl] exec ExecPIE done ok\r\n" : "[fftl] exec ExecPIE FAILED\r\n");
    if (!ok) {
        p = sappend(out, p, mx, "firefox: ld-kurono ExecPIE failed (see serial for which lib/reloc).\n");
        Scheduler::DestroyProcess(proc);
        return p;
    }
    proc->rip = entry; proc->rsp = rsp;
    proc->user_frame.rip = entry; proc->user_frame.rsp = rsp;
    proc->flags |= PROCESS_FLAG_STACK_READY;
    {   // kurono.envwatch=1 is about the top page of firefox's main stack.
        // (its env strings) is found overwritten when ICU_DATA goes missing. arm
        // the hardware write watch on the HOME= string's tail twice: by user va
        // (any process, any cr3) and by the identity address of the frame behind
        // it (a kernel write through the identity map).
        if (::g_envwatch) {
            uint64_t ph = KernelVMM::QueryMappingInAddressSpace(proc->address_space, 0x401FF000ULL) & 0x000FFFFFFFFFF000ULL;
            SerialLogger::Log("[envwatch] stack top frame phys=");
            SerialLogger::LogHex64(ph);
            SerialLogger::Log("\r\n");
            DbgWatch::Arm(0x401FFC98ULL, ph ? ph + 0xC98 : 0);
        }
    }

    LinuxSyscall::ClearConsoleOutput();
    {   // test rig: arm the one-shot crash (kurono.ffcrash=S)
        if (g_ffcrash_secs) {
            g_ffcrash_at = Scheduler::NowMs() + (uint64_t)g_ffcrash_secs * 1000;
            g_ffcrash_as = proc->address_space;
            g_ffcrash_secs = 0;
        }
    }
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);   // browser runs as the user
    int q = LinuxSyscall::ReadConsoleOutput(out + p, mx - 1 - p);
    if (q > 0) p += q;
    out[p] = 0;
    p = sappend(out, p, mx, "\nfirefox: process returned (code ");
    p = sappend_int(out, p, mx, rc);
    p = sappend(out, p, mx, ") - see serial for ld-kurono module bases + any fault.\n");
    // a crash only marks the faulting thread: the dead leader is already off ready_queue, so find a
    // live member by address space. a no-op if none is left.
    {
        uint32_t live = Scheduler::FindLivePidInAddressSpace(proc->address_space);
        if (live) {
            int kr = Scheduler::KillProcessGroup(live);
            SerialLogger::Log("[ffexit] killed leftover group via pid ");
            SerialLogger::LogDec((int)live);
            SerialLogger::Log(" rc ");
            SerialLogger::LogDec(kr);
            SerialLogger::Log("\r\n");
        }
    }
    Scheduler::DestroyProcess(proc);
    LinuxSyscall::ResetFirefoxCache();   // the next launch is a new address space
    // when firefox is gone, drop the lazily restored apps tree and its caches so the
    // desktop returns to boot baseline. skip this when apps lives on a data volume,
    // because it is the persistent install there.
    bool ff_unload = !VfsWalk::OnMount("/apps/firefox") && KVFS::Exists("/apps/firefox");
    if (ff_unload && g_ff_unload_keep) ff_unload = !PowerManager::Ending() && PersistStore::UnloadFirefox();
    else if (ff_unload) VfsWalk::RmTree("/apps/firefox");
    if (ff_unload) {
        SerialLogger::Log("[ffexit] dropped the restored /apps/firefox tree\r\n");
        // the icu and pixbuf files borrowed the on-demand asset buffers; the
        // nodes are gone, so hand those pmm blocks back too.
        KAsset::Release("ICUDT   DAT");
        KAsset::Release("PIXBUF  SO ");
    }
    // drop the browser's regenerable startup and script cache so an idle desktop returns
    // to boot baseline. the profile is kept, and on a data volume the cache is on disk so
    // it stays.
    if ((g_ff_brake & 64) && !VfsWalk::OnMount("/home/user/.cache/mozilla") &&
        KVFS::Exists("/home/user/.cache/mozilla")) {
        VfsWalk::RmTree("/home/user/.cache/mozilla");
        SerialLogger::Log("[ffexit] dropped the mozilla startup cache\r\n");
    }
    PersistStore::DropCaches();
    return p;
}

// open the user-imported video in the native player window. plays the
// embedded ssstik.kvid (transcoded from the imported mp4).
int cmd_playvideo(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    if (!EmbeddedMedia::HasSsstikKVID()) {
        return sappend(out, 0, mx, "playvideo: no imported video in this build\n");
    }
    // the ring-3 player takes a path, not the on-demand sample: expose SSSTIK.KVD as a vfs file and
    // open that (the in-kernel player, when ring 3 is off, still takes the sample).
    if (KAsset::EnsureVfsFile("/home/user/Videos/ssstik.kvid", "SSSTIK  KVD",
                              _binary_ssstik_kvid_start, _binary_ssstik_kvid_end) &&
        kui::Launch::Open("/home/user/Videos/ssstik.kvid"))
        return sappend(out, 0, mx, "playvideo: opening imported video (ssstik.kvid)...\n");
    DenjiApp::OpenSample(1);   // loads SSSTIK.KVD on demand and plays it
    return sappend(out, 0, mx, "playvideo: opening imported video (ssstik.mp4)...\n");
}

int cmd_pwd(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    const char* cwd = sh->GetVar("PWD");
    int p = sappend(out, 0, maxo, cwd ? cwd : "/");
    return sappend_char(out, p, maxo, '\n');
}

//  pwsh-setup - install powershell in alpine vm guest

int cmd_pwsh_setup(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;

    if (!Hypervisor::IsLinuxGuestEnabled() || Hypervisor::GetLinuxGuestProfile() != LINUX_GUEST_ALPINE) {
        return sappend(out, 0, maxo, "\033[31m[pwsh-setup]\033[0m PowerShell setup is only available while Alpine is the selected Linux guest.\n");
    }

    if (KuronoShell::pwsh_available) {
        p = sappend(out, p, maxo, "\033[36m[PowerShell]\033[0m Already installed.\n");
        char ver[256];
        int n = Hypervisor::AlpineExec("pwsh --version 2>/dev/null", ver, 255);
        if (n > 0) { ver[n] = 0; p = sappend(out, p, maxo, "  "); p = sappend(out, p, maxo, ver); }
        if (n > 0 && ver[n-1] != '\n') p = sappend_char(out, p, maxo, '\n');
        return p;
    }

    if (!Hypervisor::IsAlpineBooted()) {
        p = sappend(out, p, maxo, "\033[33m[pwsh-setup]\033[0m Booting Alpine VM...\n");
        Hypervisor::BootAlpineWithExtraction(50000);
        if (!Hypervisor::IsAlpineBooted()) {
            p = sappend(out, p, maxo, "\033[31m[pwsh-setup]\033[0m Failed to boot Alpine VM.\n");
            return p;
        }
        p = sappend(out, p, maxo, "\033[32m[pwsh-setup]\033[0m Alpine VM booted.\n");
    } else {
        p = sappend(out, p, maxo, "\033[32m[pwsh-setup]\033[0m Alpine VM already running.\n");
    }

    p = sappend(out, p, maxo, "\033[33m[pwsh-setup]\033[0m Installing PowerShell via apk...\n");
    p = sappend(out, p, maxo, "  Adding edge/community repository...\n");

    char result[2048];
    Hypervisor::AlpineExec(
        "echo 'http://dl-cdn.alpinelinux.org/alpine/edge/community' >> /etc/apk/repositories",
        result, (int)sizeof(result) - 1);
    Hypervisor::AlpineExec(
        "echo 'http://dl-cdn.alpinelinux.org/alpine/edge/testing' >> /etc/apk/repositories",
        result, (int)sizeof(result) - 1);

    p = sappend(out, p, maxo, "  Running apk update...\n");
    int n = Hypervisor::AlpineExec("apk update 2>&1", result, (int)sizeof(result) - 1);
    if (n > 0) { result[n] = 0; p = sappend(out, p, maxo, "  "); p = sappend(out, p, maxo, result); }

    p = sappend(out, p, maxo, "  Installing powershell...\n");
    n = Hypervisor::AlpineExec(
        "apk add --no-cache powershell 2>&1 || apk add --no-cache pwsh 2>&1",
        result, (int)sizeof(result) - 1);
    if (n > 0) { result[n] = 0; p = sappend(out, p, maxo, "  "); p = sappend(out, p, maxo, result); }

    p = sappend(out, p, maxo, "  Verifying installation...\n");
    n = Hypervisor::AlpineExec("pwsh --version 2>/dev/null", result, (int)sizeof(result) - 1);
    if (n > 0 && result[0] == 'P') {
        result[n] = 0;
        KuronoShell::pwsh_available = true;
        p = sappend(out, p, maxo, "\033[32m[pwsh-setup]\033[0m Success! ");
        p = sappend(out, p, maxo, result);
        if (result[n-1] != '\n') p = sappend_char(out, p, maxo, '\n');
        p = sappend(out, p, maxo, "  PowerShell is now available as an OS backend.\n");
        p = sappend(out, p, maxo, "  Commands found in pwsh will appear in conflict menus.\n");
        // invalidate alpine cache so new commands (pwsh) are picked up
        KuronoShell::alpine_cmd_cached = false;
    } else {
        p = sappend(out, p, maxo, "\033[33m[pwsh-setup]\033[0m Could not verify pwsh.\n");
        p = sappend(out, p, maxo, "  Alpine VM may need network access for package download.\n");
        p = sappend(out, p, maxo, "  You can try: alpine exec apk add powershell\n");
    }

    return p;
}

//  pwsh - run a powershell command directly

int cmd_pwsh(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    if (argc < 2) {
        int p = 0;
        p = sappend(out, p, maxo, "\033[36m[PowerShell]\033[0m ");
        if (!KuronoShell::pwsh_available) {
            p = sappend(out, p, maxo, "Not installed. Run 'pwsh-setup' first.\n");
        } else {
            p = sappend(out, p, maxo, "Usage: pwsh <command>\n");
            p = sappend(out, p, maxo, "  Examples:\n");
            p = sappend(out, p, maxo, "    pwsh Get-Process\n");
            p = sappend(out, p, maxo, "    pwsh Get-ChildItem /\n");
            p = sappend(out, p, maxo, "    pwsh '$PSVersionTable'\n");
            p = sappend(out, p, maxo, "    pwsh Get-Command\n");
        }
        return p;
    }

    // reconstruct command from argv[1..]
    char cmd_buf[512];
    cmd_buf[0] = 0;
    for (int i = 1; i < argc; i++) {
        if (i > 1) scat(cmd_buf, " ", 512);
        scat(cmd_buf, argv[i], 512);
    }

    return KuronoShell::RunViaPwsh(cmd_buf, out, maxo);
}

//  alpine - run any command in alpine vm guest
int cmd_alpine(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    if (argc < 2) {
        int p = 0;
        p = sappend(out, p, maxo, "\033[32m[Alpine]\033[0m Usage: alpine <command>\n");
        p = sappend(out, p, maxo, "  Run any command inside the Alpine Linux VM guest.\n");
        p = sappend(out, p, maxo, "  Examples:\n");
        p = sappend(out, p, maxo, "    alpine uname -a\n");
        p = sappend(out, p, maxo, "    alpine cat /etc/os-release\n");
        p = sappend(out, p, maxo, "    alpine ls /usr/bin\n");
        p = sappend(out, p, maxo, "    alpine python3 -c \"print('hello')\"\n");
        return p;
    }

    // reconstruct command from argv[1..]
    char cmd_buf[512];
    cmd_buf[0] = 0;
    for (int i = 1; i < argc; i++) {
        if (i > 1) scat(cmd_buf, " ", 512);
        scat(cmd_buf, argv[i], 512);
    }

    return KuronoShell::RunViaAlpine(cmd_buf, out, maxo);
}

// video encode and decode use the embedded musl-static ffmpeg (see cmd_ffmpeg above).

//  ffprobe - media file info via alpine's ffprobe
int cmd_ffprobe(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    if (argc < 2) {
        int p = 0;
        p = sappend(out, p, maxo, "\033[33m[ffprobe]\033[0m Media info via Alpine VM\n");
        p = sappend(out, p, maxo, "  Usage: ffprobe <file>\n");
        p = sappend(out, p, maxo, "  Shows codec, resolution, bitrate, duration etc.\n");
        return p;
    }

    char cmd_buf[512];
    scpy(cmd_buf, "ffprobe -hide_banner", 512);
    for (int i = 1; i < argc; i++) {
        scat(cmd_buf, " ", 512);
        scat(cmd_buf, argv[i], 512);
    }

    return KuronoShell::RunViaAlpine(cmd_buf, out, maxo);
}

//  apk - alpine package manager
int cmd_apk(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    if (argc < 2) {
        int p = 0;
        p = sappend(out, p, maxo, "\033[32m[apk]\033[0m Alpine Package Manager\n");
        p = sappend(out, p, maxo, "  Usage: apk <subcommand> [args...]\n");
        p = sappend(out, p, maxo, "  Subcommands:\n");
        p = sappend(out, p, maxo, "    apk add <pkg>    Install package\n");
        p = sappend(out, p, maxo, "    apk del <pkg>    Remove package\n");
        p = sappend(out, p, maxo, "    apk update       Update package index\n");
        p = sappend(out, p, maxo, "    apk upgrade      Upgrade all packages\n");
        p = sappend(out, p, maxo, "    apk search <q>   Search packages\n");
        p = sappend(out, p, maxo, "    apk info         List installed packages\n");
        return p;
    }

    char cmd_buf[512];
    scpy(cmd_buf, "apk", 512);
    for (int i = 1; i < argc; i++) {
        scat(cmd_buf, " ", 512);
        scat(cmd_buf, argv[i], 512);
    }

    int p = KuronoShell::RunViaAlpine(cmd_buf, out, maxo);
    // invalidate alpine command cache after package install/remove
    if (argc >= 2 && (seq(argv[1], "add") || seq(argv[1], "del"))) {
        KuronoShell::alpine_cmd_cached = false;
    }
    return p;
}

//  codecs - list registered codecs and their status
int cmd_codecs(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    p = Cli::Title(out, p, maxo, "Codecs");
    if (!CodecRegistry::GetRegisteredCount()) CodecRegistry::Init();   // nothing else fills the table
    int total = CodecRegistry::GetRegisteredCount(), loaded = 0;
    for (int i = 0; i < total; i++) {
        const CodecInfo* ci = CodecRegistry::GetCodecByIndex(i);
        if (!ci) continue;
        if (ci->available) loaded++;

        char does[64]; int d = 0; does[0] = 0;
        auto add = [&](uint32_t cap, const char* word) {
            if (!(ci->caps & cap)) return;
            if (d) d = Cli::Put(does, d, (int)sizeof(does), ", ");
            d = Cli::Put(does, d, (int)sizeof(does), word);
        };
        add(CAP_DECODE_AUDIO, "plays audio");
        add(CAP_DECODE_VIDEO, "plays video");
        add(CAP_ENCODE_AUDIO, "saves audio");
        add(CAP_ENCODE_VIDEO, "saves video");
        add(CAP_CONTAINER, "container");
        add(CAP_HARDWARE_ACCEL, "gpu");

        p = sappend(out, p, maxo, "  ");
        p = Cli::Dot(out, p, maxo, ci->available ? Cli::GOOD : Cli::OFF);
        p = sappend_char(out, p, maxo, ' ');
        p = Cli::Col(out, p, maxo, ci->name, 18);
        p = Cli::Col(out, p, maxo, does, 28);
        p = Cli::Dim(out, p, maxo, ci->file_extensions);
        p = sappend_char(out, p, maxo, '\n');
    }
    p = sappend(out, p, maxo, "\n  ");
    p = sappend_int(out, p, maxo, loaded);
    p = sappend(out, p, maxo, " of ");
    p = sappend_int(out, p, maxo, total);
    p = sappend(out, p, maxo, " ready\n\n");
    return p;
}

//
//  kurono reload    reload /etc/kurono/ui.conf and refresh all ui
//  kurono info      print os and config summary
//  kurono config    dump current config key=value pairs
//
int cmd_memboot(KuronoShell*, int argc, const char** argv, char* out, int maxo) {
    (void)argc; (void)argv;
    int n = MemBoot::Report(out, maxo - 1, true);   // mirror to serial for remote tests
    if (n < maxo - 1) { out[n++] = '\n'; out[n] = 0; }
    return n;
}

int cmd_kurono(KuronoShell*, int argc, const char** argv, char* out, int maxo) {
    int p = 0;
    if (argc < 2) {
        p = sappend(out, p, maxo,
            "kurono - system control\n"
            "\n"
            "  kurono reload    Reload UI config and refresh desktop\n"
            "  kurono info      Show system information\n"
            "  kurono config    Print current UI config\n");
        return p;
    }

    const char* sub = argv[1];

    if (seq(sub, "reload")) {
        if (!UIConfig::Reload()) {
            KuronoShell::SetExitStatus(1);
            p = sappend(out, p, maxo, "reload failed: could not read ");
            p = sappend(out, p, maxo, UIConfig::Path());
            return sappend(out, p, maxo, "\n");
        }
        DesktopEnvironment::ReloadFromConfig();
        p = sappend(out, p, maxo, "UI configuration reloaded from ");
        p = sappend(out, p, maxo, UIConfig::Path());
        p = sappend(out, p, maxo, "\n");
        return p;
    }

    if (seq(sub, "info")) {
        p = sappend(out, p, maxo, "Kurono OS 0.7.9\n");
        p = sappend(out, p, maxo, "Architecture: x86_64\n");
        p = sappend(out, p, maxo, "Filesystem:   KVFS\n");
        p = sappend(out, p, maxo, "Shell:        KuronoShell + KCL\n");
        p = sappend(out, p, maxo, "Config file:  ");
        p = sappend(out, p, maxo, UIConfig::Path());
        p = sappend(out, p, maxo, "\n");
        p = sappend(out, p, maxo, "Config ver:   ");
        p = sappend_int(out, p, maxo, (int)UIConfig::Version());
        p = sappend(out, p, maxo, "\n");
        return p;
    }

    if (seq(sub, "config")) {
        char buf[4096];
        int n = KVFS::ReadString(UIConfig::Path(), buf, sizeof(buf));
        if (n <= 0) {
            p = sappend(out, p, maxo, "(no config file)\n");
        } else {
            p = sappend(out, p, maxo, buf);
        }
        return p;
    }

    p = sappend(out, p, maxo, "kurono: unknown subcommand '");
    p = sappend(out, p, maxo, sub);
    p = sappend(out, p, maxo, "'\n");
    return p;
}

// argv flag helpers for `ken`.
static bool ken_has_flag(int argc, const char** argv, const char* flag) {
    for (int i = 1; i < argc; i++) if (seq(argv[i], flag)) return true;
    return false;
}
// match "--auth=VALUE" and return VALUE, or nullptr when there is none.
static const char* ken_auth_value(int argc, const char** argv) {
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char* pre = "--auth=";
        int k = 0; while (pre[k] && a[k] == pre[k]) k++;
        if (!pre[k]) return a + k;
    }
    return nullptr;
}

// the shell command for privilege and authentication policy. it can show or change
// the policy, password and ksa settings, and run the ksa self-test. every policy
// change is audited.
int cmd_ken(KuronoShell* sh, int argc, const char** argv, char* out, int maxo) {
    (void)sh;
    int p = 0;
    int sid = KEN::GetCurrentSession();

    if (argc < 2) {
        p = sappend(out, p, maxo, "usage: amdo policy | amdo passwd | amdo selftest\n");
        return p;
    }

    const char* sub = argv[1];

    if (seq(sub, "selftest")) {
        bool ok = KSA::SelfTest();
        p = sappend(out, p, maxo, "ksa selftest: ");
        p = sappend(out, p, maxo, ok ? "PASS" : "FAIL");
        p = sappend(out, p, maxo, " (see serial log for details)\n");
        return p;
    }

    if (seq(sub, "passwd")) {
        // the normal password-change flow, with no ksa involvement.
        KuronoShell::SetExitStatus(1);
        p = sappend(out, p, maxo, "amdo passwd: not available in the shell, no password was changed.\n");
        p = sappend(out, p, maxo, "change it in Settings (security page).\n");
        return p;
    }

    if (seq(sub, "policy")) {
        bool sov   = ken_has_flag(argc, argv, "--sovereign-override");
        bool force = ken_has_flag(argc, argv, "--force");
        bool ack   = ken_has_flag(argc, argv, "--acknowledge-risk");
        char err[160]; err[0] = 0;

        // the ksa on/off switch (same policy call Settings uses). off needs an amdo
        // approval from the shell: `amdo ken policy ksa off`.
        if (argc >= 3 && seq(argv[2], "ksa")) {
            if (argc >= 4 && (seq(argv[3], "off") || seq(argv[3], "on"))) {
                bool want = seq(argv[3], "on");
                bool ok = KEN::SetKsaEnabled(sid, want, nullptr, err, sizeof(err));
                if (ok) p = sappend(out, p, maxo, want ? "ksa is on.\n" : "ksa is off - amdo is password-only.\n");
                else {
                    p = sappend(out, p, maxo, "refused: ");
                    p = sappend(out, p, maxo, err);
                    p = sappend_char(out, p, maxo, '\n');
                    if (!want) p = sappend(out, p, maxo, "(from the shell, run it as: amdo ken policy ksa off)\n");
                }
                return p;
            }
            p = sappend(out, p, maxo, "usage: ken policy ksa on|off\n");
            return p;
        }

        // kvault enable/disable subforms.
        if (argc >= 3 && seq(argv[2], "kvault")) {
            if (argc >= 4 && seq(argv[3], "disable")) {
                bool ok = KEN::DisableKvault(sid, force, ack, sov, err, sizeof(err));
                p = sappend(out, p, maxo, ok ? "ksa (kvault) disabled.\n" : "refused: ");
                if (!ok) { p = sappend(out, p, maxo, err); p = sappend_char(out, p, maxo, '\n'); }
                if (ok && KEN::BothAuthDisabled())
                    p = sappend(out, p, maxo, "WARNING: both auth factors are now disabled.\n");
                return p;
            }
            if (argc >= 4 && seq(argv[3], "enable")) {
                bool ok = KEN::EnableKvault(sid, err, sizeof(err));
                p = sappend(out, p, maxo, ok ? "ksa (kvault) enabled.\n" : "refused: ");
                if (!ok) { p = sappend(out, p, maxo, err); p = sappend_char(out, p, maxo, '\n'); }
                return p;
            }
        }
        if (argc >= 3 && seq(argv[2], "passwd")) {
            if (argc >= 4 && seq(argv[3], "enable")) {
                bool ok = KEN::EnablePasswd(sid, err, sizeof(err));
                p = sappend(out, p, maxo, ok ? "password auth enabled.\n" : "refused: ");
                if (!ok) { p = sappend(out, p, maxo, err); p = sappend_char(out, p, maxo, '\n'); }
                return p;
            }
        }

        // --disable-passwd (requires ksa active).
        if (ken_has_flag(argc, argv, "--disable-passwd")) {
            bool ok = KEN::DisablePasswd(sid, ack, sov, err, sizeof(err));
            // also apply any --auth= mode given alongside (e.g. --auth=kvault).
            const char* mode = ken_auth_value(argc, argv);
            if (ok && mode && seq(mode, "kvault")) {
                char e2[160]; e2[0]=0; KEN::EnableKvault(sid, e2, sizeof(e2));
            }
            p = sappend(out, p, maxo, ok ? "password auth disabled.\n" : "refused: ");
            if (!ok) { p = sappend(out, p, maxo, err); p = sappend_char(out, p, maxo, '\n'); }
            return p;
        }

        // --auth=mode.
        const char* mode = ken_auth_value(argc, argv);
        if (mode) {
            KENAuthMode m;
            if (seq(mode, "passwd")) m = AUTH_PASSWD;
            else if (seq(mode, "kvault")) m = AUTH_KVAULT;
            else if (seq(mode, "both")) m = AUTH_BOTH;
            else { p = sappend(out, p, maxo, "amdo: --auth must be passwd|kvault|both\n"); return p; }
            bool ok = KEN::SetAuthMode(sid, m, sov, err, sizeof(err));
            p = sappend(out, p, maxo, ok ? "auth policy set.\n" : "refused: ");
            if (!ok) { p = sappend(out, p, maxo, err); p = sappend_char(out, p, maxo, '\n'); }
            if (ok && KEN::BothAuthDisabled())
                p = sappend(out, p, maxo, "WARNING: both auth factors are now disabled.\n");
            return p;
        }

        // when no change is asked for, show the status.
        p = sappend(out, p, maxo, "KSA / KEN auth policy\n");
        p = sappend(out, p, maxo, "  ksa switch     : ");
        p = sappend(out, p, maxo, KEN::IsKsaEnabled() ? "on\n" : "OFF (amdo is password-only)\n");
        p = sappend(out, p, maxo, "  password factor: ");
        p = sappend(out, p, maxo, KEN::IsPasswdEnabled() ? "ENABLED\n" : "disabled\n");
        p = sappend(out, p, maxo, "  kvault (ksa)   : ");
        p = sappend(out, p, maxo, KEN::IsKvaultEnabled() ? "ENABLED\n" : "disabled\n");
        p = sappend(out, p, maxo, "  effective mode : ");
        KENAuthMode em = KEN::GetAuthMode();
        p = sappend(out, p, maxo, em == AUTH_BOTH ? "both\n" : (em == AUTH_KVAULT ? "kvault\n" : "passwd\n"));
        p = sappend(out, p, maxo, "  ksa available  : ");
        p = sappend(out, p, maxo, KSA::IsAvailable() ? "yes" : "no (hypervisor not present)");
        p = sappend_char(out, p, maxo, '\n');
        p = sappend(out, p, maxo, "  ksa prompt path: ");
        p = sappend(out, p, maxo, KSA::IsAvailable()
            ? (KSA::IsRealNestedVM() ? "nested VM\n" : "EPT-isolated context (nested-virt fallback)\n")
            : "n/a\n");
        if (KEN::BothAuthDisabled())
            p = sappend(out, p, maxo, "  WARNING: both auth factors disabled - escalations show a risk warning.\n");
        return p;
    }

    // sudo-style reroute: `ken <cmd> [args]` runs <cmd> elevated.
    // shell builtins can't meaningfully run elevated (they mutate shell state),
    // and whoami is informational; everything else goes through the auth gate.
    if (seq(sub, "cd") || seq(sub, "clear") || seq(sub, "history") ||
        seq(sub, "linux") || seq(sub, "cmd") || seq(sub, "exit")) {
        p = sappend(out, p, maxo, "amdo: '");
        p = sappend(out, p, maxo, sub);
        p = sappend(out, p, maxo, "' is a shell builtin - run it directly (elevation doesn't apply).\n");
        return p;
    }
    // a guest may not escalate.
    if (KEN::GetLevel(sid) <= KEN_GUEST) {
        p = sappend(out, p, maxo, "amdo: permission denied - your role may not escalate.\n");
        return p;
    }
    // the target must exist before we bother prompting.
    ShellCommand* target = KuronoShell::FindCommand(sub);
    if (!target || !target->handler) {
        p = sappend(out, p, maxo, "amdo: command not found: ");
        p = sappend(out, p, maxo, sub);
        p = sappend_char(out, p, maxo, '\n');
        return p;
    }
    // authenticate (the interactive modal collects the credential/approval per the
    // active policy), run the command as root, then drop back.
    const char* rpre = "run '"; const char* rsuf = "' as root";
    int need = slen(rpre) + slen(rsuf);
    for (int i = 1; i < argc; i++) need += (i > 1 ? 1 : 0) + slen(argv[i]);
    char reason[SHELL_MAX_CMD + 64];
    if (need >= (int)sizeof(reason)) {   // never show a cut approval text
        p = sappend(out, p, maxo, "amdo: the command line is too long to approve, not running it.\n");
        return p;
    }
    int rp = 0;
    rp = sappend(reason, rp, (int)sizeof(reason), rpre);
    for (int i = 1; i < argc; i++) {
        if (i > 1) rp = sappend(reason, rp, (int)sizeof(reason), " ");
        rp = sappend(reason, rp, (int)sizeof(reason), argv[i]);
    }
    rp = sappend(reason, rp, (int)sizeof(reason), rsuf);
    int saved_user = -1;
    if (!KEN::SudoBegin(sid, reason, &saved_user)) {
        p = sappend(out, p, maxo, "amdo: authentication failed - not running '");
        p = sappend(out, p, maxo, sub);
        p = sappend(out, p, maxo, "'.\n");
        return p;
    }
    // whoami answers for the elevated identity, only once elevation worked
    int wrote = seq(sub, "whoami") ? sappend(out + p, 0, maxo - p, "root\n")
                                   : target->handler(sh, argc - 1, argv + 1, out + p, maxo - p);
    KEN::SudoEnd(sid, saved_user);
    if (wrote > 0) p += wrote;
    return p;
}

}  // namespace shellbuiltins
