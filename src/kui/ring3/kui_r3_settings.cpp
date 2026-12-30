// kui_r3_settings.cpp: the ring-3 side of Settings. it reuses the kernel's own shell,
#include "../../apps/settings_drivers.h"
// control kit and page sources unchanged and gives them two backends: drawing goes
// into the kui canvas, and every kernel read or write goes through the settings
// service over a unix socket. no kernel global is touched directly.
#include "../../system/linux_get.h"   // the linux download stubs below
#include "../../system/kbackup.h"     // the backup stubs below
#include "../../system/sysupdate.h"      // the update stubs below
#include "../../system/print_service.h"
#include "../../system/hw_trial.h"     // the hardware guard stubs below
#include "../../system/grub_entry.h"  // the GRUB entry stubs below
#include "../../virt/ownlinux.h"      // my linux stubs below
#include "../../net/ipv6.h"
#include "../../system/display_change.h"   // the screens, through the service
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/syscall.h>
// [setst] and the glide state live in system_settings.cpp
extern "C" uint64_t kui_r3_now_us();
namespace SettingsStat { bool Scrolling(); void Refresh(uint32_t us); void Tick(); }
void SettingsSecurityPasswordResult(int verdict);   // settings_mod_security.cpp: 1 changed, 0 refused, -1 no answer
void SettingsSecurityAdminResult(const char* username, bool admin, bool ok);   // settings_mod_security.cpp
void SettingsUserPictureResult(int verdict);
void SettingsAskResult(int verdict);
bool SettingsTouchpadOver(int x, int y);
bool SettingsTouchpadScroll(float notches);
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdio.h>
#include <time.h>
#include "../kui_internal.h"
#include "kui_rec.h"

#include "../../system/settings_proto.h"
#include "../../system/ui_config.h"
#include "../../system/logging.h"
#include "../../system/user_mgmt.h"
#include "../../system/system_update.h"
#include "../../kernel/types.h"
#include "../../ui/night_light.h"   // r3 night light shims
#include "../../ui/magnifier.h"     // r3 magnifier shims
#include "../../kernel/heap.h"
#define private public   // the pmm counters are read-only inputs here, never changed
#include "../../kernel/pmm.h"
#undef private
#include "../../kernel/taskmem.h"
#include "../../kernel/kmemx.h"
#include "../../drivers/graphics.h"
#include "../../drivers/timer.h"
#include "../../drivers/mouse.h"
#include "../../drivers/keyboard.h"
#include "../../drivers/display_mgr.h"
#include "../../drivers/intel_modeset.h"
#include "../../drivers/outputs.h"
#include "../../drivers/cpu_detect.h"
#include "../../drivers/diskguard.h"   // Settings > Storage: the disk write guard
#include "../../drivers/gpu_probe.h"
#include "../../drivers/intel_gpu.h"
#include "../../drivers/nvidia_gpu.h"
#include "../../drivers/amd_gpu.h"
#include "../../drivers/audio.h"
#include "../../drivers/audio_server.h"
#include "../../drivers/audio_backend.h"
#include "../../drivers/audio_mixer.h"
#include "../../drivers/hda.h"
#include "../../drivers/blockdev.h"
#include "../../drivers/usb.h"
#include "../../drivers/disklog.h"
#include "../../drivers/serial.h"
#include "../../net/network.h"
#include "../../net/dhcp.h"
#include "../../drivers/e1000.h"
#include "../../hal/cpufreq.h"
#include "../../ui/window_manager.h"
#include "../../ui/desktop.h"
#include "../../ui/live_wallpaper.h"   // settings > appearance > live wallpaper
#include "../../ui/style.h"
#include "../../ui/frame_pacer.h"
#include "../../ui/modern_draw.h"
#include "../../ui/ui_elements.h"
#include "../../ui/font.h"
#include "../../fs/kvfs.h"
#include "../../fs/persist.h"
#include "../../linux/kls.h"
#include "../../linux/linux_kernel.h"
#include "../../linux/linux_drivers.h"
#include "../../system/gfx_pack.h"    // graphics pack page stub
#include "../../packages/pkgmgr.h"
#include "../../system/kpkg_daemon.h"   // settings > apps stubs below
#include "../../virt/vm_host.h"
#include "../../virt/vmm.h"
#include "../../virt/hypervisor.h"
#include "../../proc/scheduler.h"
#include "../../security/ken.h"
#include "../../security/admin.h"
#include "../../apps/system_settings.h"
#include "../../apps/settings_kit.h"
#include "../../kernel/kld_bt.h"
#include "../../apps/settings_mod_storage.h"
#include "../../apps/alpine_term.h"
#include "../../ui/notification.h"
#include "../../ui/search_panel.h"
#include "../../ui/workspaces.h"

namespace {

// the config and info snapshots the service sent
struct Ent { char key[KSS_KEY_MAX]; char val[KSS_VAL_MAX]; };
Ent g_cfg[KSS_ENTRY_MAX];  int g_cfg_n = 0;
Ent g_info[KSS_INFO_MAX];  int g_info_n = 0;
uint32_t g_edit_gen = 0;   // bumped by every write to the kernel
bool g_loaded = false;
int g_info_gen = 0;   // bumped every time the info snapshot is replaced

// a page asks for a few hundred keys a frame and each walked up to 900 entries of 176 bytes: a hash table over the two
// lists, made again whenever a list changes.
struct Index { uint16_t at[4096]; const Ent* t; int n; };
Index g_ix_cfg, g_ix_info;
uint32_t key_hash(const char* s) { uint32_t h = 2166136261u; while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; } return h ^ (h >> 15); }
void index_make(Index& x, const Ent* t, int n) {
    memset(x.at, 0, sizeof(x.at));
    x.t = t; x.n = n;
    for (int i = 0; i < n; i++) {
        uint32_t h = key_hash(t[i].key) & 4095u;
        while (x.at[h] && strcmp(t[x.at[h] - 1].key, t[i].key) != 0) h = (h + 1) & 4095u;
        if (!x.at[h]) x.at[h] = (uint16_t)(i + 1);       // the first of two equal keys counts, as before
    }
}
const char* find_ent(const Ent* t, int n, const char* key) {
    Index& x = t == g_cfg ? g_ix_cfg : g_ix_info;
    if (x.t != t || x.n != n) index_make(x, t, n);
    for (uint32_t h = key_hash(key) & 4095u; x.at[h]; h = (h + 1) & 4095u) if (strcmp(t[x.at[h] - 1].key, key) == 0) return t[x.at[h] - 1].val;
    return nullptr;
}
const char* info_str(const char* key, const char* def) {
    const char* v = find_ent(g_info, g_info_n, key);
    return v ? v : def;
}
int info_int(const char* key, int def) {
    const char* v = find_ent(g_info, g_info_n, key);
    if (!v) return def;
    return (int)strtol(v, nullptr, 0);
}
long long info_ll(const char* key, long long def) {
    const char* v = find_ent(g_info, g_info_n, key);
    if (!v) return def;
    return (long long)strtoll(v, nullptr, 0);
}
const char* cfg_get(const char* key, const char* def) {
    const char* v = find_ent(g_cfg, g_cfg_n, key);
    return v ? v : def;
}
int cfg_int(const char* key, int def) {
    const char* v = find_ent(g_cfg, g_cfg_n, key);
    if (!v) return def;
    return (int)strtol(v, nullptr, 0);
}
bool cfg_bool(const char* key, bool def) {
    const char* v = find_ent(g_cfg, g_cfg_n, key);
    if (!v) return def;
    return v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y';
}
uint32_t cfg_color(const char* key, uint32_t def) {
    const char* v = find_ent(g_cfg, g_cfg_n, key);
    if (!v) return def;
    return (uint32_t)strtoul(v, nullptr, 0);
}
void cfg_put(const char* key, const char* val) {
    for (int i = 0; i < g_cfg_n; i++) {
        if (strcmp(g_cfg[i].key, key) == 0) {
            strncpy(g_cfg[i].val, val, KSS_VAL_MAX - 1);
            g_cfg[i].val[KSS_VAL_MAX - 1] = 0;
            return;
        }
    }
    if (g_cfg_n >= KSS_ENTRY_MAX) return;
    Ent* e = &g_cfg[g_cfg_n++];
    strncpy(e->key, key, KSS_KEY_MAX - 1);
    e->key[KSS_KEY_MAX - 1] = 0;
    strncpy(e->val, val, KSS_VAL_MAX - 1);
    e->val[KSS_VAL_MAX - 1] = 0;
}

// rpc keep: a connection to reuse for the next request (the service serves any number on one). without
// it, every request opens a connection of its own. returns the service's verdict (rep->ok). *replied
// says whether a whole reply came back at all: false is a refusal or no answer (timeout, lost, no
// connection).
bool rpc(const KssReq& req, KssReply* rep, KssTable* table, int* keep = nullptr, bool* replied = nullptr) {
    if (replied) *replied = false;
    if (req.kind != KSS_GET_CFG && req.kind != KSS_GET_INFO && req.kind != KSS_GET_MIXER) __atomic_add_fetch(&g_edit_gen, 1, __ATOMIC_RELAXED);   // asking for the meters writes nothing
    bool reused = keep && *keep >= 0;
    int fd = reused ? *keep : socket(AF_UNIX, SOCK_STREAM, 0);
    if (keep) *keep = -1;
    if (fd < 0) return false;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, KSS_PATH, sizeof(sa.sun_path) - 1);
    if (!reused && connect(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
        close(fd);
        return false;
    }
    const uint8_t* p = (const uint8_t*)&req;
    int left = (int)sizeof(req);
    while (left > 0) {
        ssize_t n = send(fd, p, (size_t)left, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        p += n;
        left -= (int)n;
    }
    int wait = (req.kind == KSS_ACTION) ? 30000 : 5000;
    struct pollfd pf = { fd, POLLIN, 0 };
    if (poll(&pf, 1, wait) <= 0) { close(fd); return false; }
    uint8_t* q = (uint8_t*)rep;
    int need = (int)sizeof(*rep);
    int got = 0;
    while (got < need) {
        ssize_t n = recv(fd, q + got, (size_t)(need - got), 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        got += (int)n;
    }
    if (got != need || rep->magic != KSS_REPLY_MAGIC) { close(fd); return false; }
    if (replied) *replied = true;
    if (table && rep->ok) {
        uint8_t* t = (uint8_t*)table;
        int tn = (int)sizeof(*table);
        int tg = 0;
        while (tg < tn) {
            ssize_t n = recv(fd, t + tg, (size_t)(tn - tg), 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            tg += (int)n;
        }
        if (tg != tn || table->magic != KSS_TABLE_MAGIC) { close(fd); return false; }
    }
    if (keep) *keep = fd; else close(fd);
    return rep->ok != 0;
}

KssReq req_init(uint32_t kind) {
    KssReq r;
    memset(&r, 0, sizeof(r));
    r.magic = KSS_MAGIC;
    r.kind = kind;
    return r;
}
void req_str(char* d, int mx, const char* s) {
    if (!s) { d[0] = 0; return; }
    strncpy(d, s, (size_t)(mx - 1));
    d[mx - 1] = 0;
}

// writes and actions go out on the side thread, in order: the drawing thread waited for the kernel's answer, 5 s for a
// setting and 30 for an action with a prompt. a slider's next value replaces its last one while that has not gone out.
KssReq g_q[64]; int g_qn = 0;
pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER;
bool side_wake(char what);
bool side_post(const KssReq& r) {
    if (!g_loaded || !info_int("set.smooth", 1)) return false;
    pthread_mutex_lock(&g_qlock);
    if (g_qn) {
        KssReq& l = g_q[g_qn - 1];
        if (l.kind == r.kind && !strcmp(l.key, r.key) && !strcmp(l.action, r.action) && !strcmp(l.arg, r.arg) && (l.uval == r.uval || !l.uval) &&
            (r.kind == KSS_SET || !strcmp(r.action, "audio.volume") || !strcmp(r.action, "audio.app.vol") || !strcmp(r.action, "display.brightness"))) {
            l = r; pthread_mutex_unlock(&g_qlock);
            __atomic_add_fetch(&g_edit_gen, 1, __ATOMIC_RELAXED);
            return true;
        }
    }
    bool room = g_qn < 64;
    if (room) g_q[g_qn++] = r;
    pthread_mutex_unlock(&g_qlock);
    if (!room) return false;
    __atomic_add_fetch(&g_edit_gen, 1, __ATOMIC_RELAXED);
    return side_wake('q');
}

bool set_key(const char* key, const char* val) {
    KssReq r = req_init(KSS_SET);
    req_str(r.key, sizeof(r.key), key);
    req_str(r.val, sizeof(r.val), val);
    if (side_post(r)) { cfg_put(key, val); return true; }
    KssReply rep;
    if (!rpc(r, &rep, nullptr)) return false;
    cfg_put(key, val);
    return true;
}

void action(const char* name, int32_t ival, uint32_t uval, const char* arg,
            const char* key, const char* val, const int32_t* a = nullptr,
            const int32_t* b = nullptr, uint32_t onmask = 0) {
    KssReq r = req_init(KSS_ACTION);
    req_str(r.action, sizeof(r.action), name);
    req_str(r.arg, sizeof(r.arg), arg);
    req_str(r.key, sizeof(r.key), key);
    req_str(r.val, sizeof(r.val), val);
    r.ival = ival;
    r.uval = uval;
    r.onmask = onmask;
    if (a) for (int i = 0; i < 4; i++) r.a[i] = a[i];
    if (b) for (int i = 0; i < 4; i++) r.b[i] = b[i];
    if (side_post(r)) return;
    KssReply rep;
    rpc(r, &rep, nullptr);
}

// an action whose answer is not needed on the drawing thread (account and Wi-Fi changes).
void action_async(const char* name, uint32_t uval, const char* key, const char* val) {
    KssReq r = req_init(KSS_ACTION);
    req_str(r.action, sizeof(r.action), name);
    req_str(r.key, sizeof(r.key), key);
    req_str(r.val, sizeof(r.val), val);
    r.uval = uval;
    if (side_post(r)) return;
    KssReply rep;
    rpc(r, &rep, nullptr);
}

// wipes memory the compiler must not drop: requests carry passwords.
void wipe_mem(void* p, size_t n) {
    volatile unsigned char* v = (volatile unsigned char*)p;
    for (size_t i = 0; i < n; i++) v[i] = 0;
}

// a password change posts even with the smooth fetch off: its answer comes back on the drawing thread.
// false: the request is not queued (full, or no side thread), the caller answers it itself.
bool post_answer(const KssReq& r) {
    pthread_mutex_lock(&g_qlock);
    bool room = g_qn < 64;
    if (room) g_q[g_qn++] = r;
    pthread_mutex_unlock(&g_qlock);
    if (!room) return false;
    __atomic_add_fetch(&g_edit_gen, 1, __ATOMIC_RELAXED);
    if (side_wake('q')) return true;
    // no side thread will take it: take our request back out of the queue, with its password
    pthread_mutex_lock(&g_qlock);
    if (g_qn) { g_qn--; wipe_mem(&g_q[g_qn], sizeof(KssReq)); }
    pthread_mutex_unlock(&g_qlock);
    return false;
}

// the same, but the service's verdict comes back (account changes).
bool action_ok(const char* name, uint32_t uval, const char* key, const char* val) {
    KssReq r = req_init(KSS_ACTION);
    req_str(r.action, sizeof(r.action), name);
    req_str(r.key, sizeof(r.key), key);
    req_str(r.val, sizeof(r.val), val);
    r.uval = uval;
    KssReply rep;
    rep.ok = 0;
    if (!rpc(r, &rep, nullptr)) return false;
    volatile char* v = (volatile char*)r.val;
    for (unsigned i = 0; i < sizeof(r.val); i++) v[i] = 0;
    return rep.ok != 0;
}

// drawing target for the kit
kui::raster::Target* g_target = nullptr;
kui::Window* g_kwin = nullptr;
bool g_alive = false;
bool g_focused = true;

struct ClipSave { int x0, y0, x1, y1; };
ClipSave g_clip[32];
int g_clip_sp = 0;

void target_reset(kui::raster::Target* t) { g_target = t; g_clip_sp = 0; }

}  // namespace

// settings bridge entry points
namespace SettingsBridge {

// all pages of one table into the given arrays; false if any round trip failed
static bool fetch(Ent* cfg, int& cn, Ent* inf, int& in, bool live, int* keep = nullptr) {
    KssTable* t = (KssTable*)malloc(sizeof(KssTable));
    if (!t) return false;
    KssReply rep;
    bool ok = true;
    cn = 0; in = 0;
    if (live) g_cfg_n = 0;
    for (uint32_t start = 0; start < KSS_INFO_MAX; ) {
        KssReq r = req_init(KSS_GET_CFG);
        r.uval = start;
        if (!rpc(r, &rep, t, keep)) { ok = false; break; }
        for (uint32_t i = 0; i < t->count && cn < KSS_ENTRY_MAX; i++) {
            Ent* e = &cfg[cn++];
            strncpy(e->key, t->entries[i].key, KSS_KEY_MAX - 1); e->key[KSS_KEY_MAX - 1] = 0;
            strncpy(e->val, t->entries[i].val, KSS_VAL_MAX - 1); e->val[KSS_VAL_MAX - 1] = 0;
            if (live) g_cfg_n = cn;
        }
        if (t->count < KSS_ENTRY_MAX) break;
        start += t->count;
    }
    if (live) g_info_n = 0;
    for (uint32_t start = 0; start < KSS_INFO_MAX; ) {
        KssReq r = req_init(KSS_GET_INFO);
        r.uval = start;
        if (!rpc(r, &rep, t, keep)) { ok = false; break; }
        for (uint32_t i = 0; i < t->count && in < KSS_INFO_MAX; i++) {
            Ent* e = &inf[in++];
            strncpy(e->key, t->entries[i].key, KSS_KEY_MAX - 1); e->key[KSS_KEY_MAX - 1] = 0;
            strncpy(e->val, t->entries[i].val, KSS_VAL_MAX - 1); e->val[KSS_VAL_MAX - 1] = 0;
            if (live) g_info_n = in;
        }
        if (t->count < KSS_ENTRY_MAX) break;
        start += t->count;
    }
    free(t);
    return ok;
}

// what the pages read directly, filled from the new tables
static void adopted() {
    g_info_gen++;
    PMM::usable_frames = (uint64_t)info_ll("mem.total", 0) / PAGE_SIZE;
    PMM::used_frames = (uint64_t)info_ll("mem.used", 0) / PAGE_SIZE;
    PMM::total_frames = PMM::usable_frames;
    // the account list the users page reads straight from UserManager::users.
    // the table comes in pieces and may be made anew between two of them: a name that is missing this time stays as it
    // was, or the page would be without its account for a moment.
    if (info_str("user.count", nullptr)) {
        int un = info_int("user.count", 0);
        if (un > UserManager::MAX_USERS) un = UserManager::MAX_USERS;
        for (int i = 0; i < un; i++) {
            User& u = UserManager::users[i];
            char k[32];
            snprintf(k, sizeof(k), "user.%d.name", i);
            if (!info_str(k, nullptr)) continue;
            memset(&u, 0, sizeof(u));
            strncpy(u.username, info_str(k, ""), sizeof(u.username) - 1);
            snprintf(k, sizeof(k), "user.%d.display", i);
            strncpy(u.display_name, info_str(k, ""), sizeof(u.display_name) - 1);
            snprintf(k, sizeof(k), "user.%d.admin", i);
            u.is_admin = info_int(k, 0) != 0;
            snprintf(k, sizeof(k), "user.%d.avatar", i);
            u.avatar_id = info_int(k, 0);
        }
        UserManager::user_count = un;
    }
    g_loaded = true;
    FontTTF::SetActive(UIStyle::Modern());
}

bool StartFetch();
bool Refresh() {
    // the spare copy is filled first and swapped in only when every page has arrived. A failed
    // fetch would otherwise leave the config half empty, and every switch would read its default and
    // animate there and back.
    static Ent spare_cfg[KSS_ENTRY_MAX], spare_info[KSS_INFO_MAX];
    bool smooth = !g_loaded || info_int("set.smooth", 1) != 0;
    if (smooth && g_loaded && StartFetch()) return true;   // comes after what was just asked, and draws itself
    int cn = 0, in = 0;
    if (!smooth) {
        fetch(g_cfg, cn, g_info, in, true);
    } else {
        bool ok = fetch(spare_cfg, cn, spare_info, in, false);
        if (!ok && g_loaded) return false;
        memcpy(g_cfg, spare_cfg, (size_t)cn * sizeof(Ent)); g_cfg_n = cn;
        memcpy(g_info, spare_info, (size_t)in * sizeof(Ent)); g_info_n = in;
    }
    g_ix_cfg.t = g_ix_info.t = nullptr;
    adopted();
    return true;
}

// the live pages fetch on a side thread, because one fetch can take up to 50 ms of round trips,
// and the drawing thread should not wait for that. state 0 idle, 1 asked, 2 ready to take.
static Ent a_cfg[KSS_ENTRY_MAX], a_info[KSS_INFO_MAX];
static int a_cn = 0, a_in = 0;
static int a_state = 0;
static uint32_t a_gen = 0;
static int a_pipe[2] = { -1, -1 };

static int w_pipe[2] = { -1, -1 };   // wakes the drawing thread when something is ready
static void side_done() { char c = 1; if (w_pipe[1] >= 0) (void)!write(w_pipe[1], &c, 1); }
struct SideAns { char action[32]; char key[KSS_KEY_MAX]; uint32_t uval; int verdict; };   // verdict: 1 ok, 0 refused, -1 no answer
static SideAns g_ans[16]; static int g_ans_n = 0;
static pthread_mutex_t g_ans_lock = PTHREAD_MUTEX_INITIALIZER;
static void ans_push(const KssReq& r, int verdict) {
    pthread_mutex_lock(&g_ans_lock);
    if (g_ans_n >= 16) { memmove(g_ans, g_ans + 1, sizeof(SideAns) * 15); g_ans_n = 15; }
    strncpy(g_ans[g_ans_n].action, r.action, sizeof(g_ans[g_ans_n].action) - 1);
    g_ans[g_ans_n].action[sizeof(g_ans[g_ans_n].action) - 1] = 0;
    strncpy(g_ans[g_ans_n].key, r.key, sizeof(g_ans[g_ans_n].key) - 1);
    g_ans[g_ans_n].key[sizeof(g_ans[g_ans_n].key) - 1] = 0;
    g_ans[g_ans_n].uval = r.uval;
    g_ans[g_ans_n].verdict = verdict; g_ans_n++;
    pthread_mutex_unlock(&g_ans_lock);
    side_done();
}
static bool answer_wanted(const char* action) {
    return !strcmp(action, "user.passwd") || !strcmp(action, "user.setadmin") || !strcmp(action, "display.apply") || !strcmp(action, "user.picture") || !strcmp(action, "askadmin.set");
}
void SideAnswer(const KssReq& r, int verdict) { ans_push(r, verdict); }
void MixerJob(int* keep);
static void* fetch_thread(void*) {
    for (;;) {
        char c;
        if (read(a_pipe[0], &c, 1) != 1) { if (errno == EINTR) continue; return nullptr; }
        static int keep = -1;
        if (c == 'q') {
            static KssReq r;
            pthread_mutex_lock(&g_qlock);
            bool have = g_qn > 0;
            if (have) {
                r = g_q[0];
                memmove(g_q, g_q + 1, sizeof(KssReq) * (size_t)(g_qn - 1));
                g_qn--;
                wipe_mem(&g_q[g_qn], sizeof(KssReq));   // the moved-from tail held the password
            }
            pthread_mutex_unlock(&g_qlock);
            if (have) {
                KssReply rep;
                rep.ok = 0;
                bool replied = false;
                struct timespec t0_, t1_; clock_gettime(CLOCK_MONOTONIC, &t0_);
                // an answer goes on a fresh connection: a kept one the service has closed would look like no answer
                rpc(r, &rep, nullptr, answer_wanted(r.action) ? nullptr : &keep, &replied);
                clock_gettime(CLOCK_MONOTONIC, &t1_);
                {   // [sett] one line per request: the action name, time and verdict. never the key or the value
                    static int sett_req_n_ = 0;
                    if (sett_req_n_++ < 200) {
                        long ms = (t1_.tv_sec - t0_.tv_sec) * 1000 + (t1_.tv_nsec - t0_.tv_nsec) / 1000000;
                        const char* v = !replied ? "no answer" : (rep.ok ? "ok" : "refused");
                        fprintf(stderr, "[sett] request %s took %ld ms: %s\n", r.action, ms, v);
                        fprintf(stderr, "[sett+] request %s replied=%d ok=%u keep=%d ms=%ld\n", r.action, (int)replied, rep.ok, keep, ms);
                    }
                }
                if (answer_wanted(r.action)) ans_push(r, replied ? (rep.ok != 0 ? 1 : 0) : -1);
                if (!strcmp(r.action, "user.passwd")) wipe_mem(r.val, sizeof(r.val));   // on every path
            }
            continue;
        }
        if (c == 'm') { MixerJob(&keep); side_done(); continue; }
        a_gen = __atomic_load_n(&g_edit_gen, __ATOMIC_RELAXED);
        bool ok = fetch(a_cfg, a_cn, a_info, a_in, false, &keep);
        __atomic_store_n(&a_state, ok ? 2 : 0, __ATOMIC_RELEASE);
        side_done();
    }
}

static bool side_start() {
    if (a_pipe[0] < 0) {
        pthread_t th;
        if (pipe(a_pipe) != 0) return false;
        if (pthread_create(&th, nullptr, fetch_thread, nullptr) != 0) { close(a_pipe[0]); close(a_pipe[1]); a_pipe[0] = a_pipe[1] = -1; return false; }
        pthread_detach(th);
        if (pipe(w_pipe) == 0) {
            fcntl(w_pipe[0], F_SETFL, O_NONBLOCK); fcntl(w_pipe[1], F_SETFL, O_NONBLOCK);
            kui::WatchFd(w_pipe[0], true);
        } else w_pipe[0] = w_pipe[1] = -1;
    }
    return true;
}
bool SideWake(char c) { return side_start() && write(a_pipe[1], &c, 1) == 1; }
bool SideDrain() {
    char b[64];
    if (w_pipe[0] >= 0) while (read(w_pipe[0], b, sizeof(b)) > 0) {}
    bool any = false;
    for (;;) {
        SideAns a;
        pthread_mutex_lock(&g_ans_lock);
        if (!g_ans_n) { pthread_mutex_unlock(&g_ans_lock); break; }
        a = g_ans[0];
        memmove(g_ans, g_ans + 1, sizeof(SideAns) * (size_t)(--g_ans_n));
        pthread_mutex_unlock(&g_ans_lock);
        any = true;
        if (!strcmp(a.action, "user.passwd")) SettingsSecurityPasswordResult(a.verdict);
        else if (!strcmp(a.action, "display.apply")) DisplayChange::Verdict(a.verdict);
        else if (!strcmp(a.action, "user.picture")) SettingsUserPictureResult(a.verdict);
        else if (!strcmp(a.action, "askadmin.set")) SettingsAskResult(a.verdict);
        else if (!strcmp(a.action, "user.setadmin")) SettingsSecurityAdminResult(a.key, a.uval != 0, a.verdict == 1);
    }
    return any;
}
bool StartFetch() {
    if (!side_start()) return false;
    if (__atomic_load_n(&a_state, __ATOMIC_ACQUIRE) != 0) return true;
    __atomic_store_n(&a_state, 1, __ATOMIC_RELEASE);
    char c = 1;
    if (write(a_pipe[1], &c, 1) != 1) __atomic_store_n(&a_state, 0, __ATOMIC_RELEASE);
    return true;
}

// drawing thread: take a finished fetch. true if anything on screen may differ. a fetch that began before
// the user changed something is dropped, or the old value would come back for a moment.
bool TakeFetch() {
    if (__atomic_load_n(&a_state, __ATOMIC_ACQUIRE) != 2) return false;
    bool differ = false;
    if (a_gen == __atomic_load_n(&g_edit_gen, __ATOMIC_RELAXED)) {
        differ = a_cn != g_cfg_n || a_in != g_info_n || memcmp(g_cfg, a_cfg, (size_t)a_cn * sizeof(Ent)) || memcmp(g_info, a_info, (size_t)a_in * sizeof(Ent));
        if (differ) {
            memcpy(g_cfg, a_cfg, (size_t)a_cn * sizeof(Ent)); g_cfg_n = a_cn;
            memcpy(g_info, a_info, (size_t)a_in * sizeof(Ent)); g_info_n = a_in;
            g_ix_cfg.t = g_ix_info.t = nullptr;
            adopted();
        }
    }
    __atomic_store_n(&a_state, 0, __ATOMIC_RELEASE);
    return differ;
}

bool Loaded() { return g_loaded; }
}
namespace { bool side_wake(char c) { return SettingsBridge::SideWake(c); } }
namespace SettingsBridge {

const char* InfoStr(const char* key, const char* def) { return info_str(key, def); }
int InfoInt(const char* key, int def) { return info_int(key, def); }
uint32_t EditGen() { return __atomic_load_n(&g_edit_gen, __ATOMIC_RELAXED); }

int NodeCount() { return info_int("fs.nodes", 0); }

bool AuthProbe(const char* name, const char* arg) {
    KssReq r = req_init(KSS_ACTION);
    req_str(r.action, sizeof(r.action), name);
    req_str(r.arg, sizeof(r.arg), arg);
    KssReply rep;
    return rpc(r, &rep, nullptr);
}

}  // namespace SettingsBridge

// ui config: local snapshot, every write goes to the service
const char* UIConfig::Path() { return "/system/etc/kurono/ui.conf"; }
const char* UIConfig::DefaultFile() { return ""; }
void UIConfig::Init() {}
void UIConfig::Load() {}
bool UIConfig::Reload() { SettingsBridge::Refresh(); return true; }
uint32_t UIConfig::Version() { return 1; }
uint32_t UIConfig::Color(const char* key, uint32_t fallback) { return cfg_color(key, fallback); }
int UIConfig::Int(const char* key, int fallback) { return cfg_int(key, fallback); }
bool UIConfig::Bool(const char* key, bool fallback) { return cfg_bool(key, fallback); }
const char* UIConfig::Str(const char* key, const char* fallback) { return cfg_get(key, fallback); }
void UIConfig::Set(const char* key, const char* value, bool persist) {
    (void)persist;
    if (key && value) set_key(key, value);
}
void UIConfig::SetColor(const char* key, uint32_t argb, bool persist) {
    char b[16];
    snprintf(b, sizeof(b), "0x%08X", argb);
    Set(key, b, persist);
}
void UIConfig::SetInt(const char* key, int v, bool persist) {
    char b[16];
    snprintf(b, sizeof(b), "%d", v);
    Set(key, b, persist);
}
bool UIConfig::Save() { return true; }

// kernel services the pages read
namespace {
struct Nin { int x, y, w, h; };
}

size_t KernelHeap::GetUsed() { return (size_t)info_ll("heap.used", 0); }
size_t KernelHeap::GetFree() {
    long long t = info_ll("heap.total", 0), u = info_ll("heap.used", 0);
    return t > u ? (size_t)(t - u) : 0;
}
size_t KernelHeap::GetTotal() { return (size_t)info_ll("heap.total", 0); }

uint64_t PMM::usable_frames = 0;
uint64_t PMM::total_frames = 0;
uint64_t PMM::used_frames = 0;

uint32_t Timer::GetRealMs() { return kui::NowMs(); }

int Mouse::mx = -1;
int Mouse::my = -1;
bool Mouse::IsLeftDown() { return false; }

void RuntimeLog::LogAppEvent(const char*, const char*, const char*) {}
TaskMem::AppScope::AppScope(uint32_t) { armed = false; }
TaskMem::AppScope::~AppScope() {}
volatile bool TaskMem::g_on = false;

void Keyboard::SetStickyKeys(bool) {}
void Keyboard::SetSlowKeys(uint32_t) {}
void Keyboard::SetBounceKeys(uint32_t) {}
void Keyboard::SetScreenReader(bool) {}
bool Widget::high_contrast_mode = false;

// graphics: the kit and the display page draw through the kui canvas
uint8_t* Graphics::GetBuffer() { return g_target ? (uint8_t*)g_target->px : nullptr; }
int Graphics::GetWidth() { return info_int("screen.w", 1024); }
int Graphics::GetHeight() { return info_int("screen.h", 768); }
uint32_t Graphics::GetPitch() { return g_target ? (uint32_t)(g_target->pitch * 4) : 0; }
uint8_t Graphics::GetBpp() { return 32; }
// ring 3 has no damage scissor: the kit clamps to the screen as before
void Graphics::ScissorBounds(int& x0, int& y0, int& x1, int& y1) { x0 = 0; y0 = 0; x1 = GetWidth(); y1 = GetHeight(); }
int Graphics::GetUIScale() { return cfg_int("display.ui_scale", info_int("screen.scale", 100)); }
void Graphics::RequestUIScale(int pct) { action("ui.scale", pct, 0, nullptr, nullptr, nullptr); }
bool Graphics::MultiActive() { return info_int("out.active", 0) != 0; }
void Graphics::RequestOutputConfig(int, const bool*, const int*, const int*) {}
void Graphics::ApplyPendingOutputOp() {}
bool Graphics::TakeOutputReloc(int*, int*, int*, int*) { return false; }
void Graphics::SetHighContrast(bool on) { action("a11y.contrast", 0, on ? 1 : 0, nullptr, nullptr, nullptr); }
void Graphics::SetColorFilter(int mode) { action("a11y.filter", mode, 0, nullptr, nullptr, nullptr); }
void Graphics::SetBrightness(int pct) { DisplayChange::SetBrightness(0, pct, true); }
void Graphics::MarkDirty(int, int, int, int) { if (g_kwin) g_kwin->Invalidate(); }
void Graphics::MarkUIDirty() { if (g_kwin) g_kwin->Invalidate(); }
void Graphics::RequestFrameAt(uint32_t ms) { if (g_kwin) g_kwin->RequestFrameAt(ms); }
void Graphics::FillRectAlpha(int x, int y, int w, int h, uint8_t a, uint32_t c) {
    if (g_target) kui::raster::FillRectAlpha(*g_target, x, y, w, h, a, c);
}
void Graphics::FillRectRounded(int x, int y, int w, int h, int r, uint32_t c) {
    if (g_target) kui::raster::FillRectRounded(*g_target, x, y, w, h, r, c);
}
void Graphics::PushClipRect(int x, int y, int w, int h) {
    if (!g_target) return;
    if (g_target->rec) kui::rec::PushClip(x, y, w, h);
    if (g_clip_sp < 32) g_clip[g_clip_sp] = { g_target->x0, g_target->y0, g_target->x1, g_target->y1 };
    g_clip_sp++;
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < g_target->x0) x0 = g_target->x0;
    if (y0 < g_target->y0) y0 = g_target->y0;
    if (x1 > g_target->x1) x1 = g_target->x1;
    if (y1 > g_target->y1) y1 = g_target->y1;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    g_target->x0 = x0; g_target->y0 = y0; g_target->x1 = x1; g_target->y1 = y1;
}
void Graphics::PopClipRect() {
    if (!g_target || g_clip_sp <= 0) return;
    if (g_target->rec) kui::rec::PopClip();
    g_clip_sp--;
    g_target->x0 = g_clip[g_clip_sp].x0;
    g_target->y0 = g_clip[g_clip_sp].y0;
    g_target->x1 = g_clip[g_clip_sp].x1;
    g_target->y1 = g_clip[g_clip_sp].y1;
}
void Graphics::DrawString(int x, int y, const char* s, uint32_t fg, uint32_t) {
    if (g_target && s) kui::raster::Bitmap8x16(*g_target, x, y, 16.0f, s, 1 << 30, fg);
}

uint32_t MDraw::Mix(uint32_t a, uint32_t b, int t) { return kui::raster::Mix(a, b, t); }
void MDraw::RoundRect(int x, int y, int w, int h, int r, uint32_t top, uint32_t bottom, int alpha) {
    if (g_target) kui::raster::RoundRect(*g_target, x, y, w, h, r, top, bottom, alpha);
}
void MDraw::RoundOutline(int x, int y, int w, int h, int r, uint32_t c, int alpha) {
    if (g_target) kui::raster::RoundOutline(*g_target, x, y, w, h, r, c, alpha);
}
void MDraw::Shadow(int x, int y, int w, int h, int r, int spread, int dy, int alpha) {
    if (g_target) kui::raster::Shadow(*g_target, x, y, w, h, r, spread, dy, alpha);
}

static bool mixer_ready();
// window manager: one kui window, one dummy kernel Window for the shell
namespace {
Window g_win;
WindowRenderFunc g_render_cb = nullptr;
WindowInputFunc g_input_cb = nullptr;

struct SettingsHandler : kui::AppHandler {
    bool s_skip_fetch = false;
    uint32_t s_gen = 0, s_after = 0;
    int s_step = 3;
    void OnCreate(kui::Window& w) override {
        (void)w;
        g_alive = true;
        g_focused = true;
        kui::DrawDiff(w, true);   // only what changed is painted
    }
    void OnFrame(kui::Window& w, kui::Canvas& c, uint32_t) override {
        // live pages (wi-fi scan list, devices, battery) read the info
        // snapshot: renew it at most every 500 ms while frames are drawn.
        static uint32_t last_refresh = 0;
        uint32_t now = kui::NowMs();
        // never while the page glides: the fetch is several round trips on the drawing thread
        bool smooth = SettingsBridge::InfoInt("set.smooth", 1) != 0;
        bool sync = !smooth;
        // the frame that shows fetched data must not ask for the next fetch, or it would redraw for ever
        if (s_skip_fetch) { s_skip_fetch = false; last_refresh = now; }
        else if (now - last_refresh > 500u && !(smooth && SettingsStat::Scrolling())) {
            last_refresh = now;
            if (smooth && !SettingsBridge::StartFetch()) sync = true;
        } else sync = false;
        if (sync && last_refresh == now) {
            long t0[2] = { 0, 0 }, t1[2] = { 0, 0 };   // seconds, nanoseconds
            syscall(SYS_clock_gettime, 1, t0);
            SettingsBridge::Refresh();
            syscall(SYS_clock_gettime, 1, t1);
            SettingsStat::Refresh((uint32_t)((t1[0] - t0[0]) * 1000000 + (t1[1] - t0[1]) / 1000));
        }
        kui::Canvas::Impl* ci = c.impl();
        target_reset(&ci->t);
        kui::bk::SetTextTarget(&ci->t);
        if (g_render_cb) g_render_cb(&g_win, 0, 0, c.Width(), c.Height());
        kui::bk::SetTextTarget(nullptr);
        g_target = nullptr;
        (void)w;
    }
    bool OnEvent(kui::Window& w, const kui::Event& e) override {
        (void)w;
        switch (e.type) {
        case kui::EventType::PointerMove:
            Mouse::mx = e.x; Mouse::my = e.y;
            if (g_input_cb) g_input_cb(&g_win, 5, e.x, e.y);
            return true;
        case kui::EventType::PointerDown:
            if (e.button != kui::Button::Left) return false;
            Mouse::mx = e.x; Mouse::my = e.y;
            if (g_input_cb) g_input_cb(&g_win, 6, 0, 1);
            return true;
        case kui::EventType::PointerUp:
            if (e.button != kui::Button::Left) return false;
            if (g_input_cb) g_input_cb(&g_win, 6, 0, 0);
            return true;
        case kui::EventType::Click:
            if (e.button != kui::Button::Left) return false;
            Mouse::mx = e.x; Mouse::my = e.y;
            if (g_input_cb) g_input_cb(&g_win, 1, e.x, e.y);
            return true;
        case kui::EventType::Scroll:
            if (SettingsTouchpadOver(Mouse::mx, Mouse::my)) return SettingsTouchpadScroll(e.finger ? e.dy : (float)e.scroll_steps);
            if (e.finger && SettingsBridge::InfoInt("set.smooth", 1)) {
                SystemSettings::FingerScroll(e.dy, e.scroll_end);
                if (e.scroll_steps && SKit::C.pop.open && g_input_cb) g_input_cb(&g_win, 3, e.scroll_steps, 0);
                return false;   // it asks for its frame itself
            }
            if (g_input_cb) g_input_cb(&g_win, 3, e.scroll_steps, 0);
            return true;
        case kui::EventType::KeyDown: {
            int k = e.key;
            bool shift = (e.mods & kui::M_SHIFT) != 0;
            if (k == kui::K_BS || k == kui::K_ENTER || k == kui::K_TAB || k == kui::K_BTAB ||
                k == kui::K_ESC || k == kui::K_UP || k == kui::K_DOWN || k == kui::K_LEFT ||
                k == kui::K_RIGHT || k == kui::K_HOME || k == kui::K_END || k == kui::K_PGUP ||
                k == kui::K_PGDN || k == kui::K_DEL || (k >= 32 && k <= 126)) {
                SystemSettings::KeyCode(k, shift);
            }
            return true;
        }
        case kui::EventType::Focus:
            g_focused = true;
            return true;
        case kui::EventType::Blur:
            g_focused = false;
            return true;
        default:
            break;
        }
        return false;
    }
    void OnTick(kui::Window& w, uint32_t now) override {
        static uint32_t last = 0;
        SettingsStat::Tick();
        // after a write the kernel's table follows a little later: fetch again without waiting for a
        // frame to be drawn, or a switch could sit on its old value.
        uint32_t gen = SettingsBridge::EditGen();
        if (gen != s_gen) { s_gen = gen; s_after = now; s_step = 0; }
        static const uint32_t kAfter[3] = { 150u, 600u, 1500u };
        if (s_step < 3 && now - s_after >= kAfter[s_step] && SettingsBridge::InfoInt("set.smooth", 1)) {
            s_step++; SettingsBridge::StartFetch(); w.RequestFrameAt(now + 100u);
        }
        bool answered = SettingsBridge::SideDrain();
        bool fetched = SettingsBridge::TakeFetch();
        if (fetched) s_skip_fetch = true;
        if (answered || fetched) w.Invalidate();
        if (mixer_ready()) w.Invalidate();
        {   // not in the first moments and not while something moves
            static bool warm = true; static uint32_t t0 = 0;
            if (!t0) t0 = now;
            if (warm && now - t0 > 250u && !SystemSettings::IsAnimating() && !SettingsStat::Scrolling()) {
                warm = SKit::WarmStep(1500u, kui_r3_now_us);
                if (warm) w.RequestFrameAt(now + 8u);
            }
        }
        if (now - last < 500u || SettingsStat::Scrolling()) return;   // file calls wait for a quiet moment
        last = now;
        char page[32];
        int n = kui::Fs::ReadFile("/system/run/kui/settings-page", page, (int)sizeof(page) - 1);
        if (n <= 0) return;
        if (n >= (int)sizeof(page)) n = (int)sizeof(page) - 1;
        page[n] = 0;
        int k = 0;
        while (page[k] && page[k] != '\n' && page[k] != '\r') k++;
        page[k] = 0;
        kui::Fs::Remove("/system/run/kui/settings-page");
        if (page[0]) SystemSettings::OpenPage(page);
    }
    bool OnClose(kui::Window& w) override {
        (void)w;
        g_alive = false;
        return true;
    }
    int  SaveState(char* out, int max) override { return SystemSettings::SwapState(out, max); }
    void RestoreState(kui::Window& w, const char* s) override { SystemSettings::SwapRestore(s); w.Invalidate(); }
};
}

int WindowManager::CreateWindow(const char* title, int x, int y, int w, int h,
                                WindowRenderFunc render, WindowInputFunc input) {
    if (g_kwin) return g_win.id;
    g_render_cb = render;
    g_input_cb = input;
    memset(&g_win, 0, sizeof(g_win));
    g_win.id = 1;
    g_win.state = WIN_NORMAL;
    g_win.visible = true;
    g_win.focused = true;
    g_win.resizable = true;
    g_win.closable = true;
    g_win.content_x = 0; g_win.content_y = 0;
    g_win.content_w = w; g_win.content_h = h;
    kui::WindowSpec spec;
    memset(&spec, 0, sizeof(spec));
    spec.title = title ? title : "Settings";
    spec.app_id = "settings";
    spec.w = w; spec.h = h;
    spec.min_w = 620; spec.min_h = 420;
    spec.x = x; spec.y = y;
    spec.resizable = true;
    spec.closable = true;
    spec.app_icon = -1;
    spec.bg = 0xFF18181B;
    g_kwin = kui::OpenWindow(spec, new SettingsHandler());
    if (!g_kwin) { g_alive = false; return -1; }
    return g_win.id;
}

Window* WindowManager::GetWindow(int id) {
    if (id == 1 && g_alive) return &g_win;
    return nullptr;
}
Window* WindowManager::GetFocusedWindow() {
    if (g_alive && g_focused) return &g_win;
    return nullptr;
}
void WindowManager::Focus(int id) { (void)id; if (g_kwin) g_kwin->Raise(); }
void WindowManager::BringToFront(int id) { (void)id; if (g_kwin) g_kwin->Raise(); }
void WindowManager::ReloadFromConfig() { action("wm.reload", 0, 0, nullptr, nullptr, nullptr); }

// desktop, style, taskbar
void UIStyle::Set(bool modern) {
    cfg_put("ui.style", modern ? "modern" : "classic");
    action("ui.style", 0, modern ? 1 : 0, nullptr, nullptr, nullptr);
    FontTTF::SetActive(modern);
}
bool UIStyle::Modern() { return !strcmp(cfg_get("ui.style", "modern"), "modern"); }
void UIStyle::SetMinimalIcons(bool minimal) {
    cfg_put("ui.icons", minimal ? "minimal" : "colorful");
    action("ui.icons", 0, minimal ? 1 : 0, nullptr, nullptr, nullptr);
}
bool UIStyle::MinimalIcons() { return !strcmp(cfg_get("ui.icons", "colorful"), "minimal"); }
void UIStyle::Apply() {}
void Desktop::ReloadFromConfig() { action("desktop.reload", 0, 0, nullptr, nullptr, nullptr); }
void Desktop::SetWallpaper(unsigned int c) { action("wallpaper.color", 0, c, nullptr, nullptr, nullptr); }
bool Desktop::ApplyBuiltinWallpaper(int idx) {
    action("wallpaper.builtin", idx, 0, nullptr, nullptr, nullptr);
    return true;
}
const uint8_t* Desktop::BuiltinWallpaperRGBA(int idx, int* w, int* h) {
    static uint8_t* cache[2] = { nullptr, nullptr };
    static int cache_n[2] = { 0, 0 };
    if (idx < 0 || idx > 1) return nullptr;
    if (!cache[idx]) {
        char path[64];
        snprintf(path, sizeof(path), "/system/share/kurono/wallpaper%d.rgba", idx);
        int sz = kui::Fs::FileSize(path);
        if (sz <= 0) return nullptr;
        uint8_t* p = (uint8_t*)kui::Alloc((size_t)sz);
        if (!p) return nullptr;
        if (kui::Fs::ReadFile(path, p, sz) != sz) { kui::Free(p); return nullptr; }
        cache[idx] = p;
        cache_n[idx] = sz;
    }
    if (w) *w = 960;
    if (h) *h = cache_n[idx] / (960 * 4);
    return cache[idx];
}
void DesktopEnvironment::ReloadFromConfig() { action("deskenv.reload", 0, 0, nullptr, nullptr, nullptr); }

// live wallpaper: actions to the kernel, state from the info table
namespace LiveWP {
static char s_src[4][KSS_VAL_MAX];
bool Enabled() { return info_int("livewp.enabled", 1) != 0; }
const char* Source(int out) {
    if (out < 0 || out > 3) return "";
    char k[24]; snprintf(k, sizeof(k), "livewp.src%d", out);
    strncpy(s_src[out], info_str(k, ""), KSS_VAL_MAX - 1);
    s_src[out][KSS_VAL_MAX - 1] = 0;
    return s_src[out];
}
void SetSource(int out, const char* src) { action("livewp.src", out, 0, src ? src : "", nullptr, nullptr); }
int Option(int opt) { char k[24]; snprintf(k, sizeof(k), "livewp.opt%d", opt); return info_int(k, 0); }
void SetOption(int opt, int v) { action("livewp.opt", opt, (uint32_t)v, nullptr, nullptr, nullptr); }
void RequestScan() { action("livewp.scan", 0, 0, nullptr, nullptr, nullptr); }
uint32_t ScanDone() { return (uint32_t)info_ll("livewp.scandone", 0); }
bool LazyScan() { return info_int("livewp.lazyscan", 1) != 0; }
bool Failed(int out) { char k[24]; snprintf(k, sizeof(k), "livewp.fail%d", out); return info_int(k, 0) != 0; }
int ReadFile(const char* path, void* buf, int cap) {
    int sz = kui::Fs::FileSize(path);
    if (sz <= 0) return -1;
    if (sz > cap) sz = cap;
    return kui::Fs::ReadFile(path, buf, sz);
}
}
void Taskbar::ReloadFromConfig() { action("taskbar.reload", 0, 0, nullptr, nullptr, nullptr); }

// battery
#include "../../system/battery.h"
void Battery::Tick() {}
bool Battery::Present() { return info_int("bat.present", 0) != 0; }
int Battery::Percent() { return info_int("bat.pct", -1); }
Battery::State Battery::GetState() { return (Battery::State)info_int("bat.state", 0); }
int Battery::Minutes() { return info_int("bat.min", -1); }
void Battery::Describe(char* out, int cap) { strncpy(out, info_str("bat.desc", ""), (size_t)cap - 1); out[cap - 1] = 0; }

// battery saver and history for the ring-3 Settings app: the kernel owns the
// state, these answer the bat.* info keys and send the bat.* actions of the settings service.
#include "../../system/power_saver.h"
#include "../../system/battery_history.h"
namespace {
void bat_act(const char* name, int32_t v) {
    int32_t a[4] = { v, 0, 0, 0 };
    action(name, v, 0, nullptr, nullptr, nullptr, a, nullptr, 0);
}
// the 144 buckets, parsed once per info snapshot (a page asks for them in several passes)
struct BatBucket { int8_t pct; uint8_t chg; };
BatBucket g_bat_b[BatteryHistory::BUCKETS];
int g_bat_b_n = 0;
int g_bat_b_gen = -1;
void bat_buckets() {
    if (g_bat_b_gen == g_info_gen) return;
    g_bat_b_gen = g_info_gen;
    int n = info_int("bat.hist.b", 0);
    if (n < 0) n = 0;
    if (n > BatteryHistory::BUCKETS) n = BatteryHistory::BUCKETS;
    g_bat_b_n = n;
    for (int i = 0; i < n; i++) {
        char k[24];
        snprintf(k, sizeof(k), "bat.hist.%d", i);
        const char* v = info_str(k, "-1|0");
        int p = (int)strtol(v, nullptr, 10);
        const char* bar = strchr(v, '|');
        g_bat_b[i].pct = (int8_t)(p < -1 ? -1 : (p > 100 ? 100 : p));
        g_bat_b[i].chg = (bar && bar[1] == '1') ? 1 : 0;
    }
}
}  // namespace

bool PowerSaver::On() { return info_int("bat.saver", 0) != 0; }
bool PowerSaver::Manual() { return info_int("bat.saver.man", 0) != 0; }
bool PowerSaver::Auto() { return info_int("bat.saver.auto", 1) != 0; }
int PowerSaver::Threshold() { return info_int("bat.saver.thr", 20); }
void PowerSaver::SetManual(bool on) { bat_act("bat.saver", on ? 1 : 0); SettingsBridge::Refresh(); }
void PowerSaver::SetAuto(bool on) { bat_act("bat.saver.auto", on ? 1 : 0); SettingsBridge::Refresh(); }
void PowerSaver::SetThreshold(int pct) { bat_act("bat.saver.threshold", pct); SettingsBridge::Refresh(); }
PowerSaver::CriticalAction PowerSaver::GetCriticalAction() {
    int v = info_int("bat.crit.act", 0);
    return v == 1 ? CRIT_SLEEP : (v == 2 ? CRIT_SHUTDOWN : CRIT_NONE);
}
void PowerSaver::SetCriticalAction(CriticalAction a) { bat_act("bat.crit", (int)a); SettingsBridge::Refresh(); }
bool PowerSaver::CriticalActive() { return info_int("bat.crit.on", 0) != 0; }
int PowerSaver::CriticalSeconds() { return info_int("bat.crit.secs", 0); }
void PowerSaver::CancelCritical() { bat_act("bat.crit.cancel", 0); SettingsBridge::Refresh(); }
bool PowerSaver::Dimmed() { return info_int("bat.saver.dimmed", 0) != 0; }
void PowerSaver::Describe(char* out, int cap) {
    strncpy(out, info_str("bat.saver.caps", ""), (size_t)cap - 1);
    out[cap - 1] = 0;
}
void PowerSaver::LoadSettings() {}
void PowerSaver::Start() {}
void PowerSaver::GuiTick() {}
void PowerSaver::Tick() {}
void PowerSaver::BootTestEntry() {}
void PowerSaver::BootSeedEntry() {}

int BatteryHistory::BucketCount() { bat_buckets(); return g_bat_b_n; }
bool BatteryHistory::Bucket(int i, int* avg_pct, bool* any_charging) {
    bat_buckets();
    if (i < 0 || i >= g_bat_b_n) return false;
    if (avg_pct) *avg_pct = g_bat_b[i].pct;
    if (any_charging) *any_charging = g_bat_b[i].chg != 0;
    return g_bat_b[i].pct >= 0;
}
int BatteryHistory::Count() { return info_int("bat.hist.n", 0); }
bool BatteryHistory::Get(int, Sample*) { return false; }
uint32_t BatteryHistory::FirstUnixMinute() { return (uint32_t)info_int("bat.hist.first", 0); }
void BatteryHistory::Init() {}
void BatteryHistory::AddSample(int, bool, uint32_t) {}
void BatteryHistory::Save() {}
void BatteryHistory::Clear() { bat_act("bat.hist.clear", 0); SettingsBridge::Refresh(); }
void BatteryHistory::Seed24h() {}

// kernel slots + recovery restart
#include "../../system/kernel_slots.h"
#include "../../system/recovery_restart.h"
void KernelSlots::Describe(char* out, int cap) {
    strncpy(out, info_str("boot.slots", ""), (size_t)cap - 1);
    out[cap - 1] = 0;
}
void RecoveryRestart() { action("boot.recovery", 0, 0, nullptr, nullptr, nullptr); }

// audio devices
#include "../../system/audio_devices.h"
int AudioDevices::OutputCount() { return info_int("audio.out.count", 0); }
bool AudioDevices::OutputInfo(int i, char* name, int ncap, char* label, int lcap, bool* active, bool* ready) {
    if (i < 0 || i >= OutputCount()) return false;
    char k[40];
    snprintf(k, sizeof(k), "audio.out.%d.name", i);
    if (name) { strncpy(name, info_str(k, ""), (size_t)ncap - 1); name[ncap - 1] = 0; }
    snprintf(k, sizeof(k), "audio.out.%d.label", i);
    if (label) { strncpy(label, info_str(k, ""), (size_t)lcap - 1); label[lcap - 1] = 0; }
    snprintf(k, sizeof(k), "audio.out.%d.active", i);
    if (active) *active = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "audio.out.%d.ready", i);
    if (ready) *ready = info_int(k, 0) != 0;
    return true;
}
bool AudioDevices::SelectOutput(const char* name) {
    bool ok = action_ok("audio.output", 0, name, nullptr);
    SettingsBridge::Refresh();
    return ok;
}
// the service remembers the level when the slider commit arrives.
void AudioDevices::RememberVolume(int v) { action("audio.volume", v, 1, nullptr, nullptr, nullptr); }
int AudioDevices::InputCount() { return info_int("audio.in.count", 0); }
int AudioDevices::InputVolume() { return info_int("audio.in.volume", 100); }
void AudioDevices::SetInputVolume(int v, bool commit) { action("audio.mic.volume", v, commit ? 1u : 0u, nullptr, nullptr, nullptr); }
void AudioDevices::TestOutput(const char* name) { action("audio.test", 0, 0, name, nullptr, nullptr); }

// audio and power
int AudioMixer::GetMasterVolume() { return info_int("audio.volume", 75); }
void AudioMixer::SetMasterVolume(int v) { action("audio.volume", v, 0, nullptr, nullptr, nullptr); }
void AudioMixer::SetMasterMute(bool m) { action("audio.mute", 0, m ? 1 : 0, nullptr, nullptr, nullptr); }
bool Audio::IsAvailable() { return info_int("audio.available", 0) != 0; }
void Audio::SetMasterVolume(int v) { (void)v; }
void Audio::SetMuted(bool m) { (void)m; }

// per-app mixer rows: the same AudioApps interface the kernel build
// links from audio_apps.cpp, fed by a dedicated KSS_GET_MIXER request. The big info table is cached
// 500 ms and renewed every 1.5 s, which is too slow for a level meter, so this one small table is
// fetched fresh at most every 40 ms while a page asks for the rows.
#include "../../drivers/audio_apps.h"
namespace {
struct MixRow { char name[32]; int vol; bool muted; int peak; bool playing; };
MixRow g_mix[32];
int g_mix_n = 0;
uint32_t g_mix_ms = 0;
bool g_mix_have = false;
int g_mic_level = 0;            // the microphone, asked for with the rows
uint32_t g_mic_want_ms = 0;
static bool mic_wanted() { return g_mic_want_ms && kui::NowMs() - g_mic_want_ms < 500u; }

int mix_val_int(const KssTable* t, const char* key, int def) {
    for (uint32_t i = 0; i < t->count; i++)
        if (strcmp(t->entries[i].key, key) == 0) return (int)strtol(t->entries[i].val, nullptr, 0);
    return def;
}
const char* mix_val_str(const KssTable* t, const char* key) {
    for (uint32_t i = 0; i < t->count; i++)
        if (strcmp(t->entries[i].key, key) == 0) return t->entries[i].val;
    return "";
}
void mix_take(const KssTable* t);
KssTable g_mix_tbl;             // filled by whoever asks: the side thread, or this one with set.smooth=0
int g_mix_state = 0;            // 0 free, 1 asked, 2 ready
bool g_mix_ok = false; uint32_t g_mix_gen = 0;
void mix_refresh() {
    uint32_t now = kui::NowMs();
    if (__atomic_load_n(&g_mix_state, __ATOMIC_ACQUIRE) || (g_mix_have && now - g_mix_ms < 40u)) return;
    g_mix_ms = now; g_mix_have = true;
    if (info_int("set.smooth", 1)) {
        __atomic_store_n(&g_mix_state, 1, __ATOMIC_RELEASE);
        if (side_wake('m')) return;
        __atomic_store_n(&g_mix_state, 0, __ATOMIC_RELEASE);
    }
    KssReq r = req_init(KSS_GET_MIXER);
    r.ival = mic_wanted() ? 1 : 0;
    KssReply rep;
    static int keep = -1;   // one connection for the level meter poll
    if (!rpc(r, &rep, &g_mix_tbl, &keep)) { g_mix_n = 0; return; }
    mix_take(&g_mix_tbl);
}
void mix_take(const KssTable* t) {
    int n = mix_val_int(t, "audio.app.count", 0);
    if (n < 0) n = 0;
    if (n > 32) n = 32;
    for (int i = 0; i < n; i++) {
        char k[KSS_KEY_MAX];
        MixRow& m = g_mix[i];
        memset(&m, 0, sizeof(m));
        snprintf(k, sizeof(k), "audio.app.%d.name", i);
        strncpy(m.name, mix_val_str(t, k), sizeof(m.name) - 1); m.name[sizeof(m.name) - 1] = 0;
        snprintf(k, sizeof(k), "audio.app.%d.vol", i);     m.vol = mix_val_int(t, k, 100);
        snprintf(k, sizeof(k), "audio.app.%d.muted", i);   m.muted = mix_val_int(t, k, 0) != 0;
        snprintf(k, sizeof(k), "audio.app.%d.peak", i);    m.peak = mix_val_int(t, k, 0);
        snprintf(k, sizeof(k), "audio.app.%d.playing", i); m.playing = mix_val_int(t, k, 1) != 0;
    }
    g_mix_n = n;
    g_mic_level = mix_val_int(t, "audio.mic.level", 0);
}
int mix_find(const char* name) {
    for (int i = 0; i < g_mix_n; i++) if (strcmp(g_mix[i].name, name) == 0) return i;
    return -1;
}
}  // namespace

void SettingsBridge::MixerJob(int* keep) {
    KssReq r = req_init(KSS_GET_MIXER);
    r.ival = mic_wanted() ? 1 : 0;
    KssReply rep;
    g_mix_gen = __atomic_load_n(&g_edit_gen, __ATOMIC_RELAXED);
    g_mix_ok = rpc(r, &rep, &g_mix_tbl, keep);
    __atomic_store_n(&g_mix_state, 2, __ATOMIC_RELEASE);
}
// the drawing thread, once a loop pass: true when the rows look different now
static bool mixer_ready() {
    if (__atomic_load_n(&g_mix_state, __ATOMIC_ACQUIRE) != 2) return false;
    static MixRow was[32]; const int wn = g_mix_n, ml = g_mic_level;
    memcpy(was, g_mix, sizeof(was));
    // an answer from before the last change of a slider would move it back
    if (!g_mix_ok) g_mix_n = 0;
    else if (g_mix_gen == __atomic_load_n(&g_edit_gen, __ATOMIC_RELAXED)) mix_take(&g_mix_tbl);
    __atomic_store_n(&g_mix_state, 0, __ATOMIC_RELEASE);
    return wn != g_mix_n || ml != g_mic_level || memcmp(was, g_mix, sizeof(was)) != 0;
}
int AudioDevices::InputLevel() { g_mic_want_ms = kui::NowMs(); mix_refresh(); return g_mic_level; }
int AudioApps::Count() { mix_refresh(); return g_mix_n; }
bool AudioApps::Info(int i, char* name, int ncap, int* volume, bool* muted, int* peak, bool* playing) {
    if (i < 0 || i >= g_mix_n) return false;
    const MixRow& m = g_mix[i];
    if (name && ncap > 0) { strncpy(name, m.name, (size_t)ncap - 1); name[ncap - 1] = 0; }
    if (volume) *volume = m.vol;
    if (muted) *muted = m.muted;
    if (peak) *peak = m.peak;
    if (playing) *playing = m.playing;
    return true;
}
void AudioApps::SetVolume(const char* name, int pct, bool commit) {
    if (!name) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int i = mix_find(name);
    if (i >= 0) g_mix[i].vol = pct;   // keep the slider where the user put it until the next fetch
    action("audio.app.vol", pct, commit ? 1u : 0u, nullptr, name, nullptr);
}
void AudioApps::SetMute(const char* name, bool mute) {
    if (!name) return;
    int i = mix_find(name);
    if (i >= 0) g_mix[i].muted = mute;
    action("audio.app.mute", 0, mute ? 1u : 0u, nullptr, name, nullptr);
}
// recovery actions go to the kernel through the settings service; the page
// reads the result back from the info snapshot it already refreshes.
bool AudioServer::RestartActive() {
    action("audio.restart", 0, 0, nullptr, nullptr, nullptr);
    return info_int("audio.restart_ok", 0) != 0;
}
int AudioServer::StopAllStreams() {
    action("audio.stop", 0, 0, nullptr, nullptr, nullptr);
    return info_int("audio.stopped", 0);
}
AudioServer::ServerStatus AudioServer::GetStatus() {
    static ServerStatus st;
    static char backend[32];
    strncpy(backend, info_str("audio.backend", "none"), sizeof(backend) - 1);
    backend[sizeof(backend) - 1] = 0;
    st.backend_name = backend;
    st.backend_ready = info_int("audio.ready", 0) != 0;
    st.backend_rate = (uint32_t)info_int("audio.rate", 48000);
    st.active_streams = info_int("audio.streams", 0);
    st.master_volume = info_int("audio.volume", 75);
    st.master_muted = info_int("audio.muted", 0) != 0;
    st.total_periods_submitted = 0;
    return st;
}
AudioBackend* AudioServer::ActiveBackend() { return nullptr; }
void AudioServer::PlayTone(int, int, int) { action("audio.tone", 0, 0, nullptr, nullptr, nullptr); }
bool HDAudio::IsDetected() { return info_int("audio.hda", 0) != 0; }
int HDAudio::GetCodecCount() { return info_int("audio.codecs", 0); }
uint32_t HDAudio::GetCodecVendor(int) { return 0; }

int CPUFreq::CPUCount() { return info_int("cpu.count", 1); }
const CPUFreq::CPUInfo* CPUFreq::GetCPU(uint32_t id) {
    static CPUInfo ci[32];
    static bool done = false;
    if (!done) {
        done = true;
        int n = info_int("cpu.count", 1);
        if (n > 32) n = 32;
        for (int i = 0; i < n; i++) {
            char k[32];
            snprintf(k, sizeof(k), "cpu.%d.present", i); ci[i].present = info_int(k, 0) != 0;
            snprintf(k, sizeof(k), "cpu.%d.base", i); ci[i].base_mhz = (uint16_t)info_int(k, 0);
            snprintf(k, sizeof(k), "cpu.%d.turbo", i); ci[i].turbo_mhz = (uint16_t)info_int(k, 0);
            snprintf(k, sizeof(k), "cpu.%d.cur", i); ci[i].cur_mhz = (uint16_t)info_int(k, 0);
            snprintf(k, sizeof(k), "cpu.%d.gov", i); ci[i].governor = (Governor)info_int(k, 2);
            snprintf(k, sizeof(k), "cpu.%d.pstates", i); ci[i].pstate_count = (uint8_t)info_int(k, 0);
            snprintf(k, sizeof(k), "cpu.%d.load", i); ci[i].recent_load_pct = (uint8_t)info_int(k, 0);
            ci[i].vendor = 2;
        }
    }
    if (id >= 32) return nullptr;
    return &ci[id];
}
CPUFreq::Governor CPUFreq::GetGovernor(uint32_t id) {
    const CPUInfo* ci = GetCPU(id);
    return ci ? ci->governor : GOV_ONDEMAND;
}
bool CPUFreq::SetGovernor(uint32_t, Governor) { return true; }

// storage
int BlockDev::Count() { return info_int("disk.count", 0); }
BlockDevice* BlockDev::Get(int idx) {
    static BlockDevice d[16];
    static bool done = false;
    if (!done) {
        done = true;
        int n = info_int("disk.count", 0);
        if (n > 16) n = 16;
        for (int i = 0; i < n; i++) {
            char k[40];
            snprintf(k, sizeof(k), "disk.%d.name", i); strncpy(d[i].name, info_str(k, ""), 15); d[i].name[15] = 0;
            snprintf(k, sizeof(k), "disk.%d.driver", i); strncpy(d[i].driver, info_str(k, ""), 15); d[i].driver[15] = 0;
            snprintf(k, sizeof(k), "disk.%d.model", i); strncpy(d[i].model, info_str(k, ""), 63); d[i].model[63] = 0;
            snprintf(k, sizeof(k), "disk.%d.bytes", i);
            long long bytes = info_ll(k, 0);
            d[i].capacity_lba = bytes > 0 ? (uint64_t)bytes / 512 : 0;
            d[i].sector_size = 512;
            snprintf(k, sizeof(k), "disk.%d.removable", i); d[i].removable = info_int(k, 0) != 0;
            d[i].present = d[i].name[0] != 0;
        }
    }
    return idx >= 0 && idx < 16 ? &d[idx] : nullptr;
}
uint32_t KVFS::DiskUsage(const char*) { return (uint32_t)info_ll("fs.used", 0); }
KVFSNode* KVFS::GetRoot() { return nullptr; }
bool PersistStore::Available() { return info_int("persist", 0) != 0; }
bool storage_store(uint64_t* used, uint64_t* total, uint32_t* ago_s, char* why, int cap, uint64_t* can) {
    if (used) *used = (uint64_t)info_ll("store.used", 0);
    if (total) *total = (uint64_t)info_ll("store.total", 0);
    if (ago_s) *ago_s = (uint32_t)info_ll("store.ago", 0);
    if (can) *can = (uint64_t)info_ll("store.can", 0);
    if (why && cap > 0) { strncpy(why, info_str("store.why", ""), (size_t)cap - 1); why[cap - 1] = 0; }
    return info_int("persist", 0) != 0;
}
bool storage_store_make() { return action_ok("store.make", 0, nullptr, nullptr); }

// data volume, boot partition and guest disks: the storage page reads these
// through the shared adapter (settings_mod_storage.h); ring 3 gets them from
// the settings service's info table.
bool storage_info_data(uint64_t* total, uint64_t* free, bool* journal, bool* ro) {
    bool act = info_int("datafs.active", 0) != 0;
    if(total) *total = (uint64_t)info_ll("datafs.total", 0);
    if(free) *free = (uint64_t)info_ll("datafs.free", 0);
    if(journal) *journal = info_int("datafs.journal", 0) != 0;
    if(ro) *ro = info_int("datafs.ro", 0) != 0;
    return act;
}
bool storage_move_offer(uint64_t* bytes, uint64_t* need) {
    uint64_t b = (uint64_t)info_ll("datafs.move", 0);
    if (bytes) *bytes = b;
    if (need) *need = 0;
    return b != 0;
}
uint64_t storage_grow_offer(uint64_t* now) {
    if (now) *now = (uint64_t)info_ll("datafs.growfrom", 0);
    return (uint64_t)info_ll("datafs.grow", 0);
}
bool storage_grow_start(uint32_t mb) { return action_ok("datafs.grow", mb, nullptr, nullptr); }
bool storage_move_start() { return action_ok("datafs.move", 0, nullptr, nullptr); }
bool storage_info_boot(uint64_t* total, uint64_t* free) {
    if(total) *total = (uint64_t)info_ll("boot.total", 0);
    if(free) *free = (uint64_t)info_ll("boot.free", 0);
    return info_int("boot.have", 0) != 0;
}
int storage_info_guest_disks(StorageGuestDisk* out, int max) {
    int n = info_int("guest.count", 0);
    if(n > max) n = max;
    if(n < 0) n = 0;
    for(int i = 0; i < n; i++){
        char k[40];
        snprintf(k, sizeof(k), "guest.%d.name", i);
        const char* nm = info_str(k, "");
        int j = 0;
        while(nm[j] && j < (int)sizeof(out[i].name) - 1){ out[i].name[j] = nm[j]; j++; }
        out[i].name[j] = 0;
        snprintf(k, sizeof(k), "guest.%d.bytes", i);
        out[i].bytes = (uint64_t)info_ll(k, 0);
        snprintf(k, sizeof(k), "guest.%d.part", i);
        out[i].partition = info_int(k, 0) != 0;
    }
    return n;
}

// processor, gpu, display
const char* CPUDetect::GetVendorName() { return info_str("cpu.vendor", "Unknown"); }
const char* CPUDetect::GetBrandString() { return info_str("cpu.brand", "Processor"); }
int CPUDetect::GetCoreCount() { return info_int("cpu.cores", 1); }
int CPUDetect::GetThreadCount() { return info_int("cpu.threads", 1); }
int CPUDetect::GetBaseMHz() { return info_int("cpu.base_mhz", 0); }
bool CPUDetect::HasSSE2() { return info_int("cpu.sse2", 1) != 0; }
bool CPUDetect::HasAVX() { return info_int("cpu.avx", 0) != 0; }
bool CPUDetect::HasAVX2() { return info_int("cpu.avx2", 0) != 0; }
bool CPUDetect::HasAVX512() { return info_int("cpu.avx512", 0) != 0; }
bool CPUDetect::HasAES() { return info_int("cpu.aes", 0) != 0; }
bool CPUDetect::HasRDRAND() { return info_int("cpu.rdrand", 0) != 0; }

const GpuProbeResult& GpuProbe::GetResult() {
    static GpuProbeResult r;
    static bool done = false;
    if (!done) {
        done = true;
        r.count = info_int("gpu.count", 0);
        if (r.count > GPU_PROBE_MAX) r.count = GPU_PROBE_MAX;
        r.primary_idx = info_int("gpu.primary", 0);
        r.topology = GPU_TOPO_SINGLE;
        for (int i = 0; i < r.count; i++) {
            char k[40];
            snprintf(k, sizeof(k), "gpu.%d.vendor", i); r.gpus[i].vendor_id = (uint16_t)info_int(k, 0);
            snprintf(k, sizeof(k), "gpu.%d.device", i); r.gpus[i].device_id = (uint16_t)info_int(k, 0);
            snprintf(k, sizeof(k), "gpu.%d.igpu", i); r.gpus[i].is_igpu = info_int(k, 0) != 0;
            snprintf(k, sizeof(k), "gpu.%d.desc", i); strncpy(r.gpus[i].desc, info_str(k, ""), 47); r.gpus[i].desc[47] = 0;
            r.gpus[i].present = true;
        }
    }
    return r;
}
bool IntelGPU::IsDetected() { return info_int("gpu.intel", 0) != 0; }
const char* IntelGPU::GetGenName() { return info_str("gpu.intel.gen", ""); }
bool NvidiaGPU::IsDetected() { return info_int("gpu.nvidia", 0) != 0; }
const char* NvidiaGPU::GetArchName() { return info_str("gpu.nvidia.arch", ""); }
bool AmdGPU::IsAvailable() { return info_int("gpu.amd", 0) != 0; }
const char* AmdGPU::GetArchName() { return info_str("gpu.amd.arch", ""); }

DisplayBackend DisplayManager::GetBackend() { return info_int("disp.modes", 0) ? DISPLAY_BACKEND_BGA : DISPLAY_BACKEND_NONE; }
const char* DisplayManager::GetBackendName() { return info_str("display.backend", "Framebuffer"); }
uint32_t DisplayManager::GetWidth() { return (uint32_t)info_int("display.w", info_int("screen.w", 1024)); }
uint32_t DisplayManager::GetHeight() { return (uint32_t)info_int("display.h", info_int("screen.h", 768)); }
uint8_t DisplayManager::GetBrightness() { return (uint8_t)info_int("display.brightness", 255); }
VSyncMode DisplayManager::GetVSync() { return info_int("display.vsync", 1) ? VSYNC_ON : VSYNC_OFF; }
// night light: the kernel owns the tint and the schedule; the page reads the
// saved keys and asks the service to change them.
namespace NightLight {
static void put_int(const char* key, int v) { char b[16]; snprintf(b, sizeof(b), "%d", v); cfg_put(key, b); }
bool IsOn() { return cfg_int("display.night_light", 0) != 0; }
void Set(bool on) { action("nightlight.on", 0, on ? 1 : 0, nullptr, nullptr, nullptr); put_int("display.night_light", on ? 1 : 0); }
void Toggle() { Set(!IsOn()); }
int  Strength() { return cfg_int("display.night_strength", 70); }
void SetStrength(int pct) {
    if (pct < 10) pct = 10;
    if (pct > 100) pct = 100;
    action("nightlight.strength", pct, 0, nullptr, nullptr, nullptr);
    put_int("display.night_strength", pct);
}
bool ScheduleOn() { return cfg_int("display.night_schedule", 0) != 0; }
void SetRange(int from, int to) {
    action("nightlight.range", from, (uint32_t)to, nullptr, nullptr, nullptr);
    put_int("display.night_from", from); put_int("display.night_to", to);
}
void SetSchedule(bool on) {
    action("nightlight.schedule", 0, on ? 1 : 0, nullptr, nullptr, nullptr);
    put_int("display.night_schedule", on ? 1 : 0);
    SettingsBridge::Refresh();   // the schedule may have switched the tint
}
int  FromMinutes() { return cfg_int("display.night_from", 20 * 60); }
int  ToMinutes() { return cfg_int("display.night_to", 7 * 60); }
void Init() {}
void Tick() {}
}  // namespace NightLight

// magnifier: the kernel owns the zoom. the page reads the mag.* info keys and sends the mag.*
// actions of the settings service. each setter also refreshes the snapshot, so the page shows the
// new value on its next frame.
namespace Magnifier {
static void mact(const char* name, int32_t v) {
    int32_t a[4] = { v, 0, 0, 0 };
    action(name, v, v != 0 ? 1u : 0u, nullptr, nullptr, nullptr, a, nullptr, 0);
    SettingsBridge::Refresh();
}
void Init() {}
bool IsOn() { return info_int("mag.on", 0) != 0; }
void SetOn(bool on) { mact("mag.on", on ? 1 : 0); }
void Toggle() { action("mag.toggle", 0, 0, nullptr, nullptr, nullptr); SettingsBridge::Refresh(); }
int  ZoomPct() { return info_int("mag.zoom", 200); }
int  CurrentZoomPct() { return info_int("mag.cur", 100); }
void SetZoomPct(int pct) { mact("mag.zoom", pct); }
void ZoomStep(int dir) { mact("mag.zoomstep", dir); }
int  Mode() { return info_int("mag.mode", 0); }
void SetMode(int m) { mact("mag.mode", m); }
bool Lens() { return info_int("mag.lens", 0) != 0; }
void SetLens(bool on) { mact("mag.lens", on ? 1 : 0); }
int  LensSizePct() { return info_int("mag.lens_size", 40); }
void SetLensSizePct(int pct) { mact("mag.lens_size", pct); }
bool Smooth() { return info_int("mag.smooth", 1) != 0; }
void SetSmooth(bool on) { mact("mag.smooth", on ? 1 : 0); }
bool Invert() { return info_int("mag.invert", 0) != 0; }
void SetInvert(bool on) { mact("mag.invert", on ? 1 : 0); }
bool Active() { return info_int("mag.active", 1) != 0; }
bool LensRect(int*, int*, int*, int*) { return false; }
void Tick() {}
bool SelfTest() { return true; }
void ConfigureBoot(const char*) {}
}  // namespace Magnifier

void DisplayManager::SetBrightness(uint8_t level) { DisplayChange::SetBrightness(0, (level * 100) / 255, true); }
void DisplayManager::SetVSync(VSyncMode mode) { action("display.vsync", 0, mode != VSYNC_OFF ? 1 : 0, nullptr, nullptr, nullptr); }
bool DisplayManager::SetResolution(uint32_t, uint32_t, uint8_t) { return false; }   // DisplayChange::Request
bool DisplayManager::GetSupportedModes(DisplayMode* modes, int max_count, int* count) {
    int n = info_int("mode.count", 0);
    if (n > max_count) n = max_count;
    if (n > DISPLAY_MODE_COUNT) n = DISPLAY_MODE_COUNT;
    for (int i = 0; i < n; i++) {
        char k[40];
        snprintf(k, sizeof(k), "mode.%d.w", i); modes[i].width = (uint32_t)info_int(k, 0);
        snprintf(k, sizeof(k), "mode.%d.h", i); modes[i].height = (uint32_t)info_int(k, 0);
        snprintf(k, sizeof(k), "mode.%d.bpp", i); modes[i].bpp = (uint8_t)info_int(k, 32);
        snprintf(k, sizeof(k), "mode.%d.refresh", i); modes[i].refresh_rate = (uint8_t)info_int(k, 60);
        modes[i].interlaced = false;
        modes[i].name = "";
    }
    if (count) *count = n;
    return n > 0;
}
const MonitorInfo& DisplayManager::GetMonitorInfo() {
    static MonitorInfo mi;
    static int done = -1;
    if (done != g_info_gen) {
        done = g_info_gen;
        memset(&mi, 0, sizeof(mi));
        mi.connected = true;
        strncpy(mi.name, "Display", sizeof(mi.name) - 1);
        mi.native_width = GetWidth();
        mi.native_height = GetHeight();
        mi.max_width = mi.native_width;
        mi.max_height = mi.native_height;
        mi.max_refresh = 60;
    }
    return mi;
}

// the screens: the kernel changes them, counts and takes back. what is left of the count is worked out here between two
// fetches, so the number moves evenly.
namespace DisplayChange {
static Answer g_ans_state = NONE;
static int g_seen_seq = -1;          // disp.seq when the request went out
static uint32_t g_until = 0, g_asked = 0;
static int g_left_gen = -1;
static bool g_closed = false;        // keep or go back was pressed: nothing to count until the kernel says so
static int g_bright[OUTPUT_MAX]; static uint32_t g_bright_ms[OUTPUT_MAX];
static void look() {
    if (g_left_gen == g_info_gen) return;
    g_left_gen = g_info_gen;
    int left = info_int("disp.left", 0);
    if (left <= 0) g_closed = false;
    g_until = left > 0 && !g_closed ? kui::NowMs() + (uint32_t)left : 0;
    if (g_ans_state == ASKING && g_seen_seq >= 0 && info_int("disp.seq", 0) != g_seen_seq) {
        g_ans_state = (Answer)info_int("disp.ans", (int)APPLIED); g_seen_seq = -1;
    }
}
void Verdict(int v) { if (v != 1 && g_ans_state == ASKING) { g_ans_state = REFUSED; g_seen_seq = -1; } }
bool Request(const Plan& p) {
    int32_t a[4], b[4]; uint32_t mask = 0; char mode[32]; mode[0] = 0;
    for (int i = 0; i < 4; i++) { if (p.on[i]) mask |= 1u << i; a[i] = p.ax[i]; b[i] = p.ay[i]; }
    if (p.w > 0 && p.h > 0) snprintf(mode, sizeof(mode), "%dx%d", p.w, p.h);
    g_seen_seq = info_int("disp.seq", 0); g_ans_state = ASKING; g_asked = kui::NowMs();
    action("display.apply", p.primary, (uint32_t)p.hz, mode, nullptr, nullptr, a, b, mask);
    return true;
}
Answer Result() {
    look();
    // approved, but the table with the outcome has not come yet: ask for it
    if (g_ans_state == ASKING) {
        static uint32_t last;
        if (kui::NowMs() - last > 250u) { last = kui::NowMs(); SettingsBridge::StartFetch(); }
        if (g_kwin) g_kwin->RequestFrameAt(kui::NowMs() + 100u);
    }
    return g_ans_state;
}
void Settle() { g_ans_state = NONE; }
int Left() { look(); if (!g_until) return 0; int32_t d = (int32_t)(g_until - kui::NowMs()); if (d <= 0) { SettingsBridge::StartFetch(); return 1; } return d; }
static void end(const char* a) { g_until = 0; g_closed = true; action(a, 0, 0, nullptr, nullptr, nullptr); }
void Keep() { end("screens.keep"); }
void Undo() { end("screens.undo"); }
void Identify() { action("screens.identify", 0, 0, nullptr, nullptr, nullptr); }
int Brightness(int slot) {
    if (slot < 0 || slot >= OUTPUT_MAX) return 100;
    if (g_bright_ms[slot] && kui::NowMs() - g_bright_ms[slot] < 2000u) return g_bright[slot];   // the table is a moment behind
    char k[24]; snprintf(k, sizeof(k), "out.%d.bright", slot);
    return info_int(k, 100);
}
void SetBrightness(int slot, int pct, bool save) {
    if (slot < 0 || slot >= OUTPUT_MAX) return;
    g_bright[slot] = pct; g_bright_ms[slot] = kui::NowMs() | 1u;
    action("display.brightness", pct, (uint32_t)slot | (save ? 0x100u : 0u), nullptr, nullptr, nullptr);
}
}  // namespace DisplayChange

int Outputs::Total() { return info_int("out.count", 1); }
bool Outputs::Multi() { return info_int("out.multi", 0) != 0; }
const Output* Outputs::Get(int i) {
    // read again with every new table: it was read once, so the page never saw a change of the screens
    static Output o[OUTPUT_MAX];
    static int done = -1;
    if (done != g_info_gen) {
        done = g_info_gen;
        memset(o, 0, sizeof(o));
        int n = info_int("out.count", 1);
        if (n > OUTPUT_MAX) n = OUTPUT_MAX;
        for (int k = 0; k < n; k++) {
            char key[40];
            snprintf(key, sizeof(key), "out.%d.name", k); strncpy(o[k].name, info_str(key, "Display"), 15); o[k].name[15] = 0;
            snprintf(key, sizeof(key), "out.%d.present", k); o[k].present = info_int(key, 1) != 0;
            snprintf(key, sizeof(key), "out.%d.connected", k); o[k].connected = info_int(key, 1) != 0;
            snprintf(key, sizeof(key), "out.%d.x", k); o[k].x = info_int(key, 0);
            snprintf(key, sizeof(key), "out.%d.y", k); o[k].y = info_int(key, 0);
            snprintf(key, sizeof(key), "out.%d.w", k); o[k].w = info_int(key, (int)DisplayManager::GetWidth());
            snprintf(key, sizeof(key), "out.%d.h", k); o[k].h = info_int(key, (int)DisplayManager::GetHeight());
            snprintf(key, sizeof(key), "out.%d.pw", k); o[k].pw = info_int(key, o[k].w);
            snprintf(key, sizeof(key), "out.%d.ph", k); o[k].ph = info_int(key, o[k].h);
            snprintf(key, sizeof(key), "out.%d.ax", k); o[k].ax = info_int(key, 0);
            snprintf(key, sizeof(key), "out.%d.ay", k); o[k].ay = info_int(key, 0);
            snprintf(key, sizeof(key), "out.%d.mhz", k); o[k].refresh_mhz = (uint32_t)info_int(key, 0);
            snprintf(key, sizeof(key), "out.%d.phys", k); o[k].phys = (uint64_t)info_ll(key, 0);
        }
    }
    return i >= 0 && i < OUTPUT_MAX ? &o[i] : nullptr;
}

uint32_t FramePacer::Mode() { return (uint32_t)info_int("fpc.mode", 0); }
uint32_t FramePacer::CapHz() { return (uint32_t)info_int("fpc.cap", 60); }
uint32_t FramePacer::CurrentHz() { return (uint32_t)info_int("fpc.current", 60); }
uint32_t FramePacer::CmdlineHz() { return (uint32_t)info_int("fpc.cmdline", 0); }
uint32_t FramePacer::PanelHz() { return (uint32_t)info_int("fpc.panel", 60); }
const char* FramePacer::PanelSource() { return info_str("fpc.source", "default"); }
void FramePacer::SetMode(uint32_t hz) {
    action("framepacer.mode", 0, hz, nullptr, nullptr, nullptr);
}
void FramePacer::ReloadConfig() {}
void FramePacer::OutputsChanged() {}

// external monitor refresh (the service owns the real hardware switch)
int IntelModeset::Rates(uint32_t* hz, int max) {
    if (!hz || max <= 0) return 0;
    const char* v = info_str("dp.rates", "");
    int n = 0;
    while (*v && n < max) {
        char* end = nullptr;
        long r = strtol(v, &end, 10);
        if (end == v) break;
        hz[n++] = (uint32_t)r;
        v = end;
        while (*v == ',' || *v == ' ') v++;
    }
    return n;
}
uint32_t IntelModeset::CurrentHz() { return (uint32_t)info_int("dp.hz", 0); }
uint32_t IntelModeset::CurrentMilliHz() { return CurrentHz() * 1000u; }
int IntelModeset::SetRate(char*, int, uint32_t) { return 0; }   // DisplayChange::Request
int IntelModeset::ApplySavedRate() { return 0; }
void IntelModeset::PublishOutputRate() {}

// network
const char* WiFi::WirelessChipName() { return info_str("wifi.chip", ""); }
WiFiState WiFi::GetState() { return (WiFiState)info_int("wifi.state", WIFI_OFF); }
WiFi::LinkKind WiFi::DetectedLink() { return info_int("wifi.detected", 0) ? LINK_WIFI : LINK_ETHERNET; }
const char* WiFi::StateString() {
    static const char* names[] = { "Off", "Scanning", "Connecting", "Connected", "Disconnected", "Error" };
    int s = info_int("wifi.state", 0);
    return s >= 0 && s < 6 ? names[s] : "Off";
}
int WiFi::GetNetworkCount() { return info_int("wifi.count", 0); }
WiFiNetwork* WiFi::GetNetworks() {
    static WiFiNetwork n[NET_MAX_WIFI_NETS];
    // rebuilt on every call: the scan list changes while the page is open.
    {
        int c = info_int("wifi.count", 0);
        if (c > NET_MAX_WIFI_NETS) c = NET_MAX_WIFI_NETS;
        for (int i = 0; i < c; i++) {
            char k[40];
            snprintf(k, sizeof(k), "wifi.%d.ssid", i); strncpy(n[i].ssid, info_str(k, ""), NET_MAX_SSID - 1); n[i].ssid[NET_MAX_SSID - 1] = 0;
            snprintf(k, sizeof(k), "wifi.%d.sig", i); n[i].signal_strength = info_int(k, -70);
            snprintf(k, sizeof(k), "wifi.%d.sec", i); n[i].security = (WiFiSecurity)info_int(k, 0);
            snprintf(k, sizeof(k), "wifi.%d.conn", i); n[i].connected = info_int(k, 0) != 0;
        }
    }
    return n;
}
bool WiFi::Enable() { action("wifi.enable", 0, 1, nullptr, nullptr, nullptr); return true; }
bool WiFi::Disable() { action("wifi.disable", 0, 0, nullptr, nullptr, nullptr); return true; }
bool WiFi::Scan() { action("wifi.scan", 0, 0, nullptr, nullptr, nullptr); return true; }
bool WiFi::Disconnect() { action("wifi.disconnect", 0, 0, nullptr, nullptr, nullptr); return true; }
bool WiFi::Connect(const char* ssid, const char* pass) {
    action("wifi.connect", 0, 0, nullptr, ssid, pass);
    return true;
}
WiFiNetwork* WiFi::GetConnectedNetwork() {
    int n = WiFi::GetNetworkCount();
    WiFiNetwork* w = WiFi::GetNetworks();
    for (int i = 0; i < n; i++) if (w[i].connected) return &w[i];
    return nullptr;
}
int WiFi::GetSignalStrength() { return info_int("wifi.signal", -100); }
int WiFi::SignalBars() { return info_int("wifi.bars", 0); }
bool WiFi::AutoReconnect() { return info_int("wifi.autoreconnect", 1) != 0; }
void WiFi::SetAutoReconnect(bool) {}
void WiFi::Tick() {}
int WiFi::SavedCount() { return info_int("wifi.saved.count", 0); }
bool WiFi::SavedAt(int i, char* ssid, int cap, int* security, bool* autojoin) {
    if (i < 0 || i >= SavedCount() || cap < 1) return false;
    char k[40];
    snprintf(k, sizeof(k), "wifi.saved.%d.ssid", i);
    strncpy(ssid, info_str(k, ""), (size_t)cap - 1); ssid[cap - 1] = 0;
    snprintf(k, sizeof(k), "wifi.saved.%d.sec", i);
    if (security) *security = info_int(k, 3);
    snprintf(k, sizeof(k), "wifi.saved.%d.auto", i);
    if (autojoin) *autojoin = info_int(k, 1) != 0;
    return true;
}
bool WiFi::Forget(const char* ssid) { action_async("wifi.forget", 0, ssid, nullptr); return true; }
bool WiFi::SetAutoJoin(const char* ssid, bool on) { action_async("wifi.autojoin", on ? 1 : 0, ssid, nullptr); return true; }
bool WiFi::KldBridge() { return info_int("wifi.kld", 0) != 0; }
bool WiFi::FirmwareMissing() { return info_int("wifi.nofw", 0) != 0; }
bool WiFi::FirmwareRestartNeeded() { return info_int("wifi.restart", 0) != 0; }
int Network::GetInterfaceCount() { return info_int("net.count", 0); }
NetworkInterface* Network::GetInterfaces() {
    static NetworkInterface n[NET_MAX_INTERFACES];
    static int done = -1;
    if (done != g_info_gen) {
        done = g_info_gen;
        int c = info_int("net.count", 0);
        if (c > NET_MAX_INTERFACES) c = NET_MAX_INTERFACES;
        for (int i = 0; i < c; i++) {
            char k[40];
            snprintf(k, sizeof(k), "net.%d.name", i); strncpy(n[i].name, info_str(k, ""), 15); n[i].name[15] = 0;
            snprintf(k, sizeof(k), "net.%d.type", i); n[i].type = (NICType)info_int(k, NIC_NONE);
            snprintf(k, sizeof(k), "net.%d.state", i); n[i].state = (NICState)info_int(k, NIC_DOWN);
            snprintf(k, sizeof(k), "net.%d.ip", i); {
                const char* ip = info_str(k, "0.0.0.0");
                unsigned a = 0, b = 0, c2 = 0, d = 0;
                sscanf(ip, "%u.%u.%u.%u", &a, &b, &c2, &d);
                n[i].ip.bytes[0] = (unsigned char)a; n[i].ip.bytes[1] = (unsigned char)b;
                n[i].ip.bytes[2] = (unsigned char)c2; n[i].ip.bytes[3] = (unsigned char)d;
            }
            {
                unsigned m[6] = { 0, 0, 0, 0, 0, 0 };
                snprintf(k, sizeof(k), "net.%d.mac", i);
                sscanf(info_str(k, ""), "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]);
                for (int q = 0; q < 6; q++) n[i].mac.bytes[q] = (unsigned char)m[q];
            }
            snprintf(k, sizeof(k), "net.%d.gw", i); {
                const char* ip = info_str(k, "0.0.0.0");
                unsigned a = 0, b = 0, c2 = 0, d = 0;
                sscanf(ip, "%u.%u.%u.%u", &a, &b, &c2, &d);
                n[i].gateway.bytes[0] = (unsigned char)a; n[i].gateway.bytes[1] = (unsigned char)b;
                n[i].gateway.bytes[2] = (unsigned char)c2; n[i].gateway.bytes[3] = (unsigned char)d;
            }
            snprintf(k, sizeof(k), "net.%d.dns", i); {
                const char* ip = info_str(k, "0.0.0.0");
                unsigned a = 0, b = 0, c2 = 0, d = 0;
                sscanf(ip, "%u.%u.%u.%u", &a, &b, &c2, &d);
                n[i].dns.bytes[0] = (unsigned char)a; n[i].dns.bytes[1] = (unsigned char)b;
                n[i].dns.bytes[2] = (unsigned char)c2; n[i].dns.bytes[3] = (unsigned char)d;
            }
            snprintf(k, sizeof(k), "net.%d.rx_packets", i); n[i].rx_packets = (unsigned)info_int(k, 0);
            snprintf(k, sizeof(k), "net.%d.tx_packets", i); n[i].tx_packets = (unsigned)info_int(k, 0);
            snprintf(k, sizeof(k), "net.%d.rx_bytes", i); n[i].rx_bytes = (unsigned)info_int(k, 0);
            snprintf(k, sizeof(k), "net.%d.tx_bytes", i); n[i].tx_bytes = (unsigned)info_int(k, 0);
        }
    }
    return n;
}
NetworkInterface* Network::GetInterface(const char* name) {
    NetworkInterface* n = GetInterfaces();
    int c = GetInterfaceCount();
    for (int i = 0; i < c && i < NET_MAX_INTERFACES; i++) if (!strcmp(n[i].name, name)) return &n[i];
    return nullptr;
}
void Network::IPToString(IPv4Address ip, char* out, int max) {
    if (!out || max <= 0) return;
    snprintf(out, (size_t)max, "%u.%u.%u.%u", ip.bytes[0], ip.bytes[1], ip.bytes[2], ip.bytes[3]);
}
IPv4Address Network::MakeIP(unsigned char a, unsigned char b, unsigned char c, unsigned char d) {
    IPv4Address ip;
    ip.bytes[0] = a; ip.bytes[1] = b; ip.bytes[2] = c; ip.bytes[3] = d;
    return ip;
}
void IPv6::AddressText(char* global, char* link, char* router) {
    snprintf(global, 40, "%s", info_str("net.ip6", ""));
    snprintf(link, 40, "%s", info_str("net.ip6ll", ""));
    snprintf(router, 40, "%s", info_str("net.router6", ""));
}
void Network::GetDNSServers(uint32_t* primary, uint32_t* secondary) {
    if (primary) *primary = (uint32_t)info_int("net.dns1", 0);
    if (secondary) *secondary = (uint32_t)info_int("net.dns2", 0);
}

// dhcp status read through the settings service
bool Dhcp::IsBound() { return info_int("dhcp.bound", 0) != 0; }
const char* Dhcp::StateString() { return info_str("dhcp.state", "idle"); }
uint32_t Dhcp::LeaseSeconds() { return 0; }
uint32_t Dhcp::LeaseRemainingSeconds() { return (uint32_t)info_int("dhcp.lease_left", 0); }
uint32_t Dhcp::GetServer() { return (uint32_t)info_int("dhcp.server", 0); }
uint32_t Dhcp::GetPrimaryDNS() { return (uint32_t)info_int("dhcp.dns1", 0); }
uint32_t Dhcp::GetSecondaryDNS() { return (uint32_t)info_int("dhcp.dns2", 0); }

// nic counters for the status rows
bool E1000::IsDetected() { return info_int("net.detected", 0) != 0; }
uint32_t E1000::GetRxBytes() { return (uint32_t)info_int("net.rx_bytes", 0); }
uint32_t E1000::GetTxBytes() { return (uint32_t)info_int("net.tx_bytes", 0); }
uint32_t E1000::GetRxCount() { return (uint32_t)info_int("net.rx_packets", 0); }
uint32_t E1000::GetTxCount() { return (uint32_t)info_int("net.tx_packets", 0); }

// drivers, usb, users, sessions
LinuxDriver* LinuxDriverFramework::GetDrivers() {
    static LinuxDriver d[48];
    static bool done = false;
    if (!done) {
        done = true;
        int n = info_int("drv.count", 0);
        if (n > 48) n = 48;
        for (int i = 0; i < n; i++) {
            char k[40];
            snprintf(k, sizeof(k), "drv.%d.name", i); strncpy(d[i].name, info_str(k, ""), LDRV_MAX_NAME - 1);
            snprintf(k, sizeof(k), "drv.%d.desc", i); strncpy(d[i].description, info_str(k, ""), LDRV_MAX_DESC - 1);
            snprintf(k, sizeof(k), "drv.%d.ver", i); strncpy(d[i].version, info_str(k, ""), sizeof(d[i].version) - 1);
            snprintf(k, sizeof(k), "drv.%d.cat", i); d[i].category = (LinuxDriverCategory)info_int(k, LDRV_CAT_OTHER);
            snprintf(k, sizeof(k), "drv.%d.state", i); d[i].state = (LinuxDriverState)info_int(k, LDRV_UNLOADED);
            snprintf(k, sizeof(k), "drv.%d.bound", i); d[i].bound = info_int(k, 0) != 0;
        }
    }
    return d;
}
int LinuxDriverFramework::GetDriverCount() { return info_int("drv.count", 0); }
bool USB::IsDetected() { return info_int("usb.detected", 0) != 0; }
int USB::GetPortCount() { return info_int("usb.ports", 0); }
int USB::GetDeviceCount() { return info_int("usb.count", 0); }
const USBDeviceInfo* USB::GetDevice(int i) {
    static USBDeviceInfo d[16];
    static bool done = false;
    if (!done) {
        done = true;
        int n = info_int("usb.count", 0);
        if (n > 16) n = 16;
        for (int k = 0; k < n; k++) {
            char key[40];
            snprintf(key, sizeof(key), "usb.%d.conn", k); d[k].connected = info_int(key, 0) != 0;
            snprintf(key, sizeof(key), "usb.%d.man", k); strncpy(d[k].manufacturer, info_str(key, ""), sizeof(d[k].manufacturer) - 1);
            snprintf(key, sizeof(key), "usb.%d.prod", k); strncpy(d[k].product, info_str(key, ""), sizeof(d[k].product) - 1);
            snprintf(key, sizeof(key), "usb.%d.port", k); d[k].port = (uint8_t)info_int(key, 0);
            snprintf(key, sizeof(key), "usb.%d.speed", k); d[k].speed = (uint8_t)info_int(key, 0);
        }
    }
    return i >= 0 && i < 16 ? &d[i] : nullptr;
}
const char* USB::SpeedName(uint8_t speed) {
    switch (speed) {
    case 1: return "Low speed";
    case 2: return "Full speed";
    case 3: return "High speed";
    case 4: return "SuperSpeed";
    default: return "Unknown";
    }
}
User UserManager::users[16];
int UserManager::user_count = 0;
int UserManager::current_user = 0;
int UserManager::GetUserCount() { return info_int("user.count", 0); }
int UserManager::GetCurrentUserIndex() { return info_int("user.cur", 0); }
const char* UserManager::GetCurrentUsername() {
    static char b[32];
    int i = GetCurrentUserIndex();
    snprintf(b, sizeof(b), "user.%d.name", i);
    return info_str(b, "user");
}
const char* UserManager::GetCurrentDisplayName() {
    static char b[32];
    int i = GetCurrentUserIndex();
    snprintf(b, sizeof(b), "user.%d.display", i);
    return info_str(b, "");
}
bool UserManager::IsUsernameValid(const char* u) {
    if (!u) return false;
    int n = (int)strlen(u);
    if (n < 3 || n > 31) return false;
    if (!(u[0] >= 'a' && u[0] <= 'z')) return false;
    for (int i = 0; i < n; i++) {
        char c = u[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    }
    return true;
}
bool UserManager::IsUsernameTaken(const char* u) {
    int n = GetUserCount();
    for (int i = 0; i < n; i++) {
        char k[32];
        snprintf(k, sizeof(k), "user.%d.name", i);
        if (!strcmp(info_str(k, ""), u)) return true;
    }
    return false;
}
bool UserManager::AddUser(const char* username, const char* password) {
    action("user.add", 0, 0, nullptr, username, password);
    return true;
}
bool UserManager::SetDisplayName(const char*, const char* name) {
    int me = GetCurrentUserIndex(), n = 0, ink = 0;
    if (me < 0 || me >= MAX_USERS) return false;
    for (; name[n]; n++) { unsigned char c = (unsigned char)name[n]; if (c < 32 || c == 127 || c == ':' || c == '[' || c == ']' || c == '=') return false; if (c != ' ') ink++; }
    if (n > 47 || !ink) return false;
    strncpy(users[me].display_name, name, 47); users[me].display_name[47] = 0;
    action("user.name", 0, 0, name, nullptr, nullptr);
    return true;
}
bool UserManager::SetPicture(const char*, int id, const char* file) {
    int me = GetCurrentUserIndex();
    if (me < 0 || me >= MAX_USERS) return false;
    users[me].avatar_id = id;           // shown at once, the next table confirms it
    action("user.picture", id, 0, file, nullptr, nullptr);
    return true;
}
bool UserManager::SetAdmin(const char* username, bool admin) {
    int admins = 0, target = -1;
    int n = user_count; if (n > MAX_USERS) n = MAX_USERS;
    for (int i = 0; i < n; i++) {
        if (users[i].is_admin) admins++;
        if (!strcmp(users[i].username, username)) target = i;
    }
    if (!admin && target >= 0 && users[target].is_admin && admins <= 1) return false;
    KssReq r = req_init(KSS_ACTION);
    req_str(r.action, sizeof(r.action), "user.setadmin");
    req_str(r.key, sizeof(r.key), username);
    r.uval = admin ? 1 : 0;
    if (!post_answer(r)) {
        KssReply rep; rep.ok = 0;
        bool replied = false;
        rpc(r, &rep, nullptr, nullptr, &replied);
        SettingsBridge::SideAnswer(r, replied ? (rep.ok != 0 ? 1 : 0) : -1);   // the page takes it back on a refusal
    }
    if (target >= 0) users[target].is_admin = admin;
    return true;
}
// old and new travel as "old\nnew" in one value field (128 bytes).
bool UserManager::ChangePassword(const char* username, const char* old_pw, const char* new_pw) {
    char v[KSS_VAL_MAX];
    int p = 0;
    for (int i = 0; old_pw && old_pw[i] && p < KSS_VAL_MAX - 2; i++) v[p++] = old_pw[i];
    v[p++] = '\n';
    for (int i = 0; new_pw && new_pw[i] && p < KSS_VAL_MAX - 1; i++) v[p++] = new_pw[i];
    v[p] = 0;
    KssReq r = req_init(KSS_ACTION);
    req_str(r.action, sizeof(r.action), "user.passwd");
    req_str(r.key, sizeof(r.key), username);
    req_str(r.val, sizeof(r.val), v);
    volatile char* w = v;
    for (int i = 0; i < KSS_VAL_MAX; i++) w[i] = 0;
    if (!post_answer(r)) {
        KssReply rep; rep.ok = 0;
        bool replied = false;
        rpc(r, &rep, nullptr, nullptr, &replied);
        SettingsBridge::SideAnswer(r, replied ? (rep.ok != 0 ? 1 : 0) : -1);   // the page shows Changing... until OnTick takes this
    }
    wipe_mem(r.val, sizeof(r.val));
    return true;
}
// whether anything asks at all. off is a question the kernel puts to the person, so the answer comes later:
// true here means it was sent
bool AdminGate::EnforceEnabled() { return info_int("askadmin.flag", 0) == 0; }
bool AdminGate::AskingOn() { return info_int("askadmin.on", 1) != 0; }
bool AdminGate::SetAsking(bool on) {
    KssReq r = req_init(KSS_ACTION);
    req_str(r.action, sizeof(r.action), "askadmin.set");
    r.uval = on ? 1 : 0;
    return post_answer(r);
}
// the ksa switch: the kernel service runs the real KEN::SetKsaEnabled; the service's reason
// text comes back through err. the password rides in the value field and is wiped.
bool KEN::IsKsaEnabled() { return info_int("ksa.on", 1) != 0; }
bool KEN::SetKsaEnabled(int, bool enable, const char* password, char* err, int err_max) {
    KssReq r = req_init(KSS_ACTION);
    req_str(r.action, sizeof(r.action), "ksa.set");
    req_str(r.val, sizeof(r.val), password);
    r.uval = enable ? 1 : 0;
    KssReply rep;
    rep.ok = 0;
    rep.why[0] = 0;
    bool got = rpc(r, &rep, nullptr);
    volatile char* v = (volatile char*)r.val;
    for (unsigned i = 0; i < sizeof(r.val); i++) v[i] = 0;
    if (err && err_max > 0) {
        const char* m = got ? rep.why : "the settings service did not answer";
        int i = 0;
        while (m[i] && i < err_max - 1) { err[i] = m[i]; i++; }
        err[i] = 0;
    }
    return got && rep.ok != 0;
}
int KEN::GetCurrentSession() { return info_int("ken.level", -1) >= 0 ? 0 : -1; }
KENLevel KEN::GetLevel(int) { return (KENLevel)info_int("ken.level", 0); }
KENSession* KEN::GetSession(int i) {
    static KENSession s[KEN_MAX_SESSIONS];
    static bool done = false;
    if (!done) {
        done = true;
        int n = info_int("ken.sessions", 0);
        if (n > KEN_MAX_SESSIONS) n = KEN_MAX_SESSIONS;
        for (int k = 0; k < n; k++) s[k].active = true;
    }
    return i >= 0 && i < KEN_MAX_SESSIONS ? &s[i] : nullptr;
}

// system, packages, kmemx
KLSState KLS::GetState() { return (KLSState)info_int("kls.state", KLS_STOPPED); }
void KLS::Start() { action("kls.start", 0, 0, nullptr, nullptr, nullptr); }
void KLS::Stop() { action("kls.stop", 0, 0, nullptr, nullptr, nullptr); }
const char* KLS::GetKernelVersion() { return info_str("kls.kernel", "unknown"); }
int KLS::LinuxProcessCount() { return info_int("kls.procs", 0); }
KLSConfig* KLS::GetConfig() {
    static KLSConfig c;
    static bool done = false;
    if (!done) {
        done = true;
        strncpy(c.hostname, info_str("hostname", "kurono"), sizeof(c.hostname) - 1);
        strncpy(c.linux_root, "/", sizeof(c.linux_root) - 1);
        strncpy(c.default_shell, "/bin/sh", sizeof(c.default_shell) - 1);
        c.share_home = true;
        c.share_tmp = true;
        c.auto_mount_ext4 = true;
    }
    return &c;
}
const char* LinuxKernel::GetVersion() { return info_str("linux.version", "4.19"); }
bool SystemUpdate::HasPendingUpdate() { return info_int("update.pending", 0) != 0; }
const char* PackageManager::GetLastSyncMessage() { return info_str("pkg.sync", "Never"); }
const char* PackageManager::GetRepositoryHost() { return info_str("pkg.repo", "kurono.satorut.com"); }
int PackageManager::InstalledCount() { return info_int("pkg.installed", 0); }
int PackageManager::AvailableCount() { return info_int("pkg.available", 0); }
int PackageManager::GetPendingUpdateCount() { return info_int("pkg.pending", 0); }
bool PackageManager::SyncRepository() { action("pkg.sync", 0, 0, nullptr, nullptr, nullptr); return true; }

// settings > apps: the signed index's packages and the kpkg worker's job, read from the
// info snapshot (pkg.<i>.a = name|version|latest|state|builtin|bytes|license, .d, .s).
namespace {
Package g_pk[PKG_MAX_PACKAGES];
int g_pk_n = 0;
int g_pk_gen = -1;
// a job this process just asked for, shown as queued until the snapshot shows the worker
uint32_t g_job_req_ms = 0;
char g_job_req_pkg[KpkgDaemon::KPKG_NAME_LEN];
int g_job_req_op = 0;

bool job_req_fresh() { return g_job_req_ms && (uint32_t)(kui::NowMs() - g_job_req_ms) < 2500u; }

void pk_copy(char* d, size_t cap, const char* s, size_t len) {
    size_t n = len < cap - 1 ? len : cap - 1;
    memcpy(d, s, n);
    d[n] = 0;
}

void pk_load() {
    if (g_pk_gen == g_info_gen) return;
    g_pk_gen = g_info_gen;
    g_pk_n = 0;
    int n = info_int("pkg.n", 0);
    for (int i = 0; i < n && g_pk_n < PKG_MAX_PACKAGES; i++) {
        char k[32];
        snprintf(k, sizeof(k), "pkg.%d.a", i);
        const char* a = info_str(k, nullptr);
        if (!a || !a[0]) continue;
        Package& p = g_pk[g_pk_n];
        memset(&p, 0, sizeof(p));
        const char* f[7];
        size_t fl[7];
        int nf = 0;
        const char* q = a;
        while (nf < 7) {
            const char* e = q;
            while (*e && !(*e == '|' && nf < 6)) e++;
            f[nf] = q; fl[nf] = (size_t)(e - q); nf++;
            if (!*e) break;
            q = e + 1;
        }
        if (nf < 7) continue;
        char num[24];
        pk_copy(p.name, sizeof(p.name), f[0], fl[0]);
        pk_copy(p.version, sizeof(p.version), f[1], fl[1]);
        pk_copy(p.latest_version, sizeof(p.latest_version), f[2], fl[2]);
        pk_copy(num, sizeof(num), f[3], fl[3]); p.state = (PkgState)atoi(num);
        pk_copy(num, sizeof(num), f[4], fl[4]); p.builtin = (unsigned char)atoi(num);
        pk_copy(num, sizeof(num), f[5], fl[5]); p.size_bytes = strtoull(num, nullptr, 10);
        p.size = (unsigned int)((p.size_bytes + 1023ull) / 1024ull);
        pk_copy(p.license, sizeof(p.license), f[6], fl[6]);
        snprintf(k, sizeof(k), "pkg.%d.d", i);
        strncpy(p.description, info_str(k, ""), sizeof(p.description) - 1);
        snprintf(k, sizeof(k), "pkg.%d.s", i);
        strncpy(p.source, info_str(k, ""), sizeof(p.source) - 1);
        p.v3 = 1;
        g_pk_n++;
    }
}
}  // namespace
int PackageManager::GetPackageCount() { pk_load(); return g_pk_n; }
Package* PackageManager::GetPackage(int i) { pk_load(); return (i >= 0 && i < g_pk_n) ? &g_pk[i] : nullptr; }
bool PackageManager::RepoSigned() { return info_int("pkg.signed", 0) != 0; }
namespace KpkgDaemon {
bool IsBusy() { return info_int("pkg.job.busy", 0) != 0 || job_req_fresh(); }
void GetStatus(JobStatus* o) {
    memset(o, 0, sizeof(*o));
    if (job_req_fresh() && info_int("pkg.job.busy", 0) == 0) {
        o->state = KPKG_QUEUED;
        o->op = (JobOp)g_job_req_op;
        strncpy(o->package, g_job_req_pkg, sizeof(o->package) - 1);
        strncpy(o->message, "queued", sizeof(o->message) - 1);
        return;
    }
    o->state = (JobState)info_int("pkg.job.state", 0);
    o->op = (JobOp)info_int("pkg.job.op", 0);
    o->percent = info_int("pkg.job.pct", 0);
    strncpy(o->package, info_str("pkg.job.pkg", ""), sizeof(o->package) - 1);
    strncpy(o->message, info_str("pkg.job.msg", ""), sizeof(o->message) - 1);
}
bool RequestOp(JobOp op, const char* package, bool force) {
    if (IsBusy()) return false;
    const char* name = "pkg.sync";
    switch (op) {
        case OP_INSTALL: name = "pkg.install"; break;
        case OP_REMOVE: name = "pkg.remove"; break;
        case OP_UPDATE: name = "pkg.update"; break;
        case OP_UPDATE_ALL: name = "pkg.updateall"; break;
        case OP_SYNC: name = "pkg.sync"; break;
    }
    KssReq r = req_init(KSS_ACTION);
    req_str(r.action, sizeof(r.action), name);
    req_str(r.arg, sizeof(r.arg), package);
    r.uval = force ? 1u : 0u;
    KssReply rep;
    rep.ok = 0;
    // the service answers once the administrator prompt is settled; denied is false
    if (!rpc(r, &rep, nullptr) || !rep.ok) return false;
    g_job_req_ms = kui::NowMs() | 1u;
    g_job_req_op = (int)op;
    strncpy(g_job_req_pkg, package ? package : "", sizeof(g_job_req_pkg) - 1);
    g_job_req_pkg[sizeof(g_job_req_pkg) - 1] = 0;
    return true;
}
}  // namespace KpkgDaemon

// Settings > Storage: the disk write guard (drivers/diskguard.h in the kernel)
namespace DiskGuard {
bool On() { return info_int("diskguard.on", 0) != 0; }
int BootLock() { return info_int("diskguard.lock", -1); }
bool SetEnabled(bool on) { return action_ok("diskguard.set", on ? 1u : 0u, nullptr, nullptr); }
uint64_t Refused() { return (uint64_t)info_ll("diskguard.refused", 0); }
int OtherPartitions() { return info_int("diskguard.others", 0); }
void ApplySaved() {}
}
// the Date & time switch (net/sntp.cpp in the kernel)
namespace Sntp {
bool Enabled() { return info_int("ntp.enabled", 1) != 0; }
void SetEnabled(bool on) { action("ntp.enable", on ? 1 : 0, 0, nullptr, nullptr, nullptr); }
void RequestSync() { action("ntp.sync", 0, 0, nullptr, nullptr, nullptr); }
int  SecondsSinceSync() { return info_int("ntp.ago_s", -1); }
}
bool KMemX::IsEnabled() { return info_int("kmemx.enabled", 0) != 0; }
int KMemX::PoolPct() { return info_int("kmemx.pool_pct", 20); }
int KMemX::Threshold() { return info_int("kmemx.threshold", 6); }
bool KMemX::Enable() { action("kmemx.enable", 0, 1, nullptr, nullptr, nullptr); return true; }
int KMemX::Disable() { action("kmemx.disable", 0, 0, nullptr, nullptr, nullptr); return 0; }
bool KMemX::SetPoolPct(int pct) { action("kmemx.pool", pct, 0, nullptr, nullptr, nullptr); return true; }
void KMemX::SetThreshold(int gen) { action("kmemx.threshold", gen, 0, nullptr, nullptr, nullptr); }
void KMemX::WriteConfFile() {}
const KMemX::Stats& KMemX::GetStats() {
    static Stats s;
    s.pool_used = (uint64_t)info_ll("kmemx.pool_used", 0);
    s.pool_bytes = (uint64_t)info_ll("kmemx.pool_bytes", 0);
    s.bytes_saved = (uint64_t)info_ll("kmemx.saved", 0);
    return s;
}
int KMemX::RatioX100() { return info_int("kmemx.ratio", 100); }

// the linux download (system/linux_get.cpp, through the settings service)
namespace LinuxGet {
bool Enabled() { return info_int("lg.enabled", 0) != 0; }
bool Busy() { return info_int("lg.busy", 0) != 0; }
bool Start(int distro, uint32_t flags, char* why, int cap) {
    if (why && cap) why[0] = 0;
    action("lg.start", distro, flags, nullptr, nullptr, nullptr);
    return true;
}
void Cancel() { action("lg.cancel", 0, 0, nullptr, nullptr, nullptr); }
void GetStatus(Status* o) {
    memset(o, 0, sizeof(*o));
    o->running = info_int("lg.running", 0) != 0;
    o->phase = info_int("lg.phase", 0);
    o->distro = info_int("lg.distro", -1);
    o->guest_ok = info_int("lg.guest_ok", 0) != 0;
    o->fw_ok = info_int("lg.fw_ok", 0) != 0;
    o->bytes = (uint64_t)info_ll("lg.bytes", 0);
    o->rate = (uint32_t)info_ll("lg.rate", 0);
    o->pct = info_int("lg.pct", 0);
    o->step = info_int("lg.step", 0);
    o->steps = info_int("lg.steps", 0);
    o->fw_files = info_int("lg.fw_files", 0);
    o->phase_done = (uint64_t)info_ll("lg.phase_done", 0);
    o->phase_total = (uint64_t)info_ll("lg.phase_total", 0);
    o->elapsed_ms = (uint32_t)info_ll("lg.elapsed", 0);
    strncpy(o->label, info_str("lg.label", ""), sizeof(o->label) - 1);
    strncpy(o->detail, info_str("lg.detail", ""), sizeof(o->detail) - 1);
}
}  // namespace LinuxGet

// the graphics pack (system/gfx_pack.cpp, through the settings service)
namespace GfxPack {
bool Needed() { return info_int("gfx.needed", 0) != 0; }
Info State() {
    Info i;
    memset(&i, 0, sizeof(i));
    i.phase = (uint8_t)info_int("gfx.phase", 0);
    i.kind = (uint8_t)info_int("gfx.kind", 0);
    i.pct = (uint8_t)info_int("gfx.pct", 0);
    i.size_bytes = (uint64_t)info_ll("gfx.size", 0);
    i.dl_done = (uint64_t)info_ll("gfx.dldone", 0);
    i.dl_total = (uint64_t)info_ll("gfx.dltotal", 0);
    strncpy(i.version, info_str("gfx.version", ""), sizeof(i.version) - 1);
    strncpy(i.label, info_str("gfx.label", ""), sizeof(i.label) - 1);
    strncpy(i.why, info_str("gfx.why", ""), sizeof(i.why) - 1);
    return i;
}
bool Start() { action("gfx.start", 0, 0, nullptr, nullptr, nullptr); return true; }
bool Remove() { action("gfx.remove", 0, 0, nullptr, nullptr, nullptr); return true; }
void Cancel() { action("gfx.cancel", 0, 0, nullptr, nullptr, nullptr); }
uint64_t SizeBytes() { return (uint64_t)info_ll("gfx.size", 0); }
const char* KindName() { return info_str("gfx.kindname", ""); }
bool FirstBootDefault() { return info_int("gfx.firstboot", 0) != 0; }
bool ResolvePath(const char*, char*, int) { return false; }
}  // namespace GfxPack

// backup and restore (system/kbackup.cpp, through the settings service). the service packs
// each target as "bk.t.N.a" = dev|part|size|free|kind|removable|has|backup_bytes|fs|label and
// "bk.t.N.b" = when|model|why, each plan line as "bk.pl.N" = sev|text
namespace SysUpdate {   // system updates (system/sysupdate): the kernel does the work
bool Request(Op op) { action(op == OP_BACK ? "up.back" : op == OP_CHECK ? "up.check" : "up.install", 0, 0, nullptr, nullptr, nullptr); return true; }
void Restart() { action("up.restart", 0, 0, nullptr, nullptr, nullptr); }
bool CanGoBack() { return info_int("up.back", 0) != 0; }
void GetStatus(Status* o) {
    memset(o, 0, sizeof(*o));
    o->busy = info_int("up.busy", 0) != 0;
    o->restart_needed = info_int("up.restart", 0) != 0;
    o->pct = info_int("up.pct", 0);
    strncpy(o->msg, info_str("up.msg", ""), sizeof(o->msg) - 1);
}
void RunningVersion(char* out, int cap) { strncpy(out, info_str("up.ver", ""), (size_t)cap - 1); out[cap - 1] = 0; }
}  // namespace SysUpdate

namespace KBackup {
static const char* bk_field(const char* s, char* out, int cap) {
    int n = 0;
    while (*s && *s != '|') { if (n < cap - 1) out[n++] = *s; s++; }
    out[n] = 0;
    return *s == '|' ? s + 1 : s;
}
static void bk_cpy(char* d, const char* s, int cap) { strncpy(d, s, (size_t)cap - 1); d[cap - 1] = 0; }
bool Enabled() { return info_int("bk.enabled", 0) != 0; }
bool Busy() { return info_int("bk.busy", 0) != 0; }
void Cancel() { action("bk.cancel", 0, 0, nullptr, nullptr, nullptr); }
void RestartNow() { action("bk.restart", 0, 0, nullptr, nullptr, nullptr); }
bool StartScan(char* why, int cap) { if (why && cap) why[0] = 0; action("bk.scan", 0, 0, nullptr, nullptr, nullptr); return true; }
bool StartBackup(int t, uint32_t opt, char* why, int cap) { if (why && cap) why[0] = 0; action("bk.backup", t, opt, nullptr, nullptr, nullptr); return true; }
bool StartInspect(int t, char* why, int cap) { if (why && cap) why[0] = 0; action("bk.inspect", t, 0, nullptr, nullptr, nullptr); return true; }
bool StartRestore(uint32_t opt, char* why, int cap) { if (why && cap) why[0] = 0; action("bk.restore", 0, opt, nullptr, nullptr, nullptr); return true; }
void GetStatus(Status* o) {
    memset(o, 0, sizeof(*o));
    o->op = info_int("bk.op", 0);
    o->running = info_int("bk.running", 0) != 0;
    o->result = info_int("bk.result", 0);
    o->pct = info_int("bk.pct", 0);
    o->done = (uint64_t)info_ll("bk.done", 0);
    o->total = (uint64_t)info_ll("bk.total", 0);
    o->files_done = (uint32_t)info_int("bk.fdone", 0);
    o->files_total = (uint32_t)info_int("bk.ftotal", 0);
    o->elapsed_ms = (uint32_t)info_ll("bk.elapsed", 0);
    o->restart_needed = info_int("bk.restart_needed", 0) != 0;
    bk_cpy(o->label, info_str("bk.label", ""), sizeof(o->label));
    bk_cpy(o->detail, info_str("bk.detail", ""), sizeof(o->detail));
}
int Targets(Target* out, int max) {
    int n = info_int("bk.nt", 0);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) {
        char k[24], f[80];
        Target& t = out[i];
        memset(&t, 0, sizeof(t));
        t.dev = -1;
        snprintf(k, sizeof(k), "bk.t.%d.a", i);
        const char* s = info_str(k, "");
        s = bk_field(s, t.dev_name, sizeof(t.dev_name));
        s = bk_field(s, f, sizeof(f)); t.part_no = atoi(f);
        s = bk_field(s, f, sizeof(f)); t.size_bytes = strtoull(f, nullptr, 10);
        s = bk_field(s, f, sizeof(f)); t.free_bytes = strtoull(f, nullptr, 10);
        s = bk_field(s, f, sizeof(f)); t.kind = atoi(f);
        s = bk_field(s, f, sizeof(f)); t.removable = atoi(f) != 0;
        s = bk_field(s, f, sizeof(f)); t.has_backup = atoi(f) != 0;
        s = bk_field(s, f, sizeof(f)); t.backup_bytes = strtoull(f, nullptr, 10);
        s = bk_field(s, t.fs, sizeof(t.fs));
        s = bk_field(s, t.label, sizeof(t.label));
        snprintf(k, sizeof(k), "bk.t.%d.b", i);
        s = info_str(k, "");
        s = bk_field(s, t.backup_when, sizeof(t.backup_when));
        s = bk_field(s, t.model, sizeof(t.model));
        s = bk_field(s, t.why, sizeof(t.why));
    }
    return n;
}
void GetSource(Source* o) {
    memset(o, 0, sizeof(*o));
    o->valid = info_int("bk.src.valid", 0) != 0;
    o->n_files = (uint32_t)info_int("bk.src.n", 0);
    o->data_bytes = (uint64_t)info_ll("bk.src.data", 0);
    o->config_bytes = (uint64_t)info_ll("bk.src.config", 0);
    o->guest_bytes = (uint64_t)info_ll("bk.src.guest", 0);
    o->media_bytes = (uint64_t)info_ll("bk.src.media", 0);
    o->login_bytes = (uint64_t)info_ll("bk.src.login", 0);
    o->log_bytes = (uint64_t)info_ll("bk.src.log", 0);
    o->pack_bytes = (uint64_t)info_ll("bk.src.pack", 0);
    o->n_pack = (uint32_t)info_int("bk.src.npack", 0);
    o->guest_files = (uint32_t)info_int("bk.src.nguest", 0);
    o->guest_on_partition[0] = info_int("bk.src.gpa", 0) != 0;
    o->guest_on_partition[1] = info_int("bk.src.gpd", 0) != 0;
}
void GetPlan(uint32_t opt, Plan* p) {
    static uint32_t last = 0xFFFFFFFFu;
    if (opt != last) { action("bk.planopt", 0, opt, nullptr, nullptr, nullptr); last = opt; }
    memset(p, 0, sizeof(*p));
    p->valid = info_int("bk.pl.valid", 0) != 0;
    if (!p->valid) return;
    p->can_restore = info_int("bk.pl.can", 0) != 0;
    p->blocked = info_int("bk.pl.blocked", 0) != 0;
    p->manifest_ok = true;
    bk_cpy(p->created, info_str("bk.pl.created", ""), sizeof(p->created));
    bk_cpy(p->kernel, info_str("bk.pl.kernel", ""), sizeof(p->kernel));
    p->same_kernel = info_int("bk.pl.samek", 0) != 0;
    p->same_partition = info_int("bk.pl.samep", 0) != 0;
    p->n_files = (uint32_t)info_int("bk.pl.nfiles", 0);
    p->n_ok = (uint32_t)info_int("bk.pl.nok", 0);
    p->n_bad = (uint32_t)info_int("bk.pl.nbad", 0);
    p->n_new = (uint32_t)info_int("bk.pl.new", 0);
    p->n_replace = (uint32_t)info_int("bk.pl.repl", 0);
    p->n_keep = (uint32_t)info_int("bk.pl.keep", 0);
    p->n_refused = (uint32_t)info_int("bk.pl.refused", 0);
    p->write_bytes = (uint64_t)info_ll("bk.pl.write", 0);
    p->free_bytes = (uint64_t)info_ll("bk.pl.free", 0);
    p->short_bytes = (uint64_t)info_ll("bk.pl.short", 0);
    p->guest_bytes = (uint64_t)info_ll("bk.pl.guestb", 0);
    p->media_bytes = (uint64_t)info_ll("bk.pl.mediab", 0);
    p->has_guests = info_int("bk.pl.hasg", 0) != 0;
    p->has_logins = info_int("bk.pl.hasl", 0) != 0;
    p->has_media = info_int("bk.pl.hasm", 0) != 0;
    p->has_logs = info_int("bk.pl.haso", 0) != 0;
    p->n_newer_local = (uint32_t)info_int("bk.pl.newer", 0);
    p->n_pack_missing = (uint32_t)info_int("bk.pl.packmiss", 0);
    int n = info_int("bk.pl.n", 0);
    if (n > PLAN_LINES) n = PLAN_LINES;
    for (int i = 0; i < n; i++) {
        char k[24]; snprintf(k, sizeof(k), "bk.pl.%d", i);
        const char* s = info_str(k, "");
        char sv[8];
        s = bk_field(s, sv, sizeof(sv));
        p->lines[p->n_lines].sev = (uint8_t)atoi(sv);
        bk_cpy(p->lines[p->n_lines].text, s, sizeof(p->lines[0].text));
        p->n_lines++;
    }
}
}  // namespace KBackup

// hardware start guard (system/hw_trial.cpp, through the settings service)
namespace HwTrial {
bool Known(const char* name) {
    int n = info_int("hw.count", 0);
    for (int i = 0; i < n && i < 16; i++) {
        char k[24]; snprintf(k, sizeof(k), "hw.%d.name", i);
        if (strcmp(info_str(k, ""), name ? name : "") == 0) return true;
    }
    return false;
}
int Count() { return info_int("hw.count", 0); }
const char* NameAt(int i) {
    static char b[16]; char k[24];
    snprintf(k, sizeof(k), "hw.%d.name", i);
    strncpy(b, info_str(k, ""), 15); b[15] = 0;
    return b;
}
const char* HumanName(int i) {
    static char b[24]; char k[24];
    snprintf(k, sizeof(k), "hw.%d.human", i);
    strncpy(b, info_str(k, ""), 23); b[23] = 0;
    return b;
}
bool GetState(const char* name, St* out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    int n = info_int("hw.count", 0);
    int idx = -1;
    for (int i = 0; i < n && i < 16; i++) {
        char k[24]; snprintf(k, sizeof(k), "hw.%d.name", i);
        if (strcmp(info_str(k, ""), name ? name : "") == 0) { idx = i; break; }
    }
    if (idx < 0) return false;
    char k[32];
    snprintf(k, sizeof(k), "hw.%d.enabled", idx); out->enabled = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.marked", idx); out->marked = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.retry", idx); out->retry = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.running", idx); out->running = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.watching", idx); out->watching = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.waiting", idx); out->waiting = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.ok", idx); out->ok = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.failed", idx); out->failed = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.flagset", idx); out->flag_set = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.flagon", idx); out->flag_on = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.guardoff", idx); out->guard_off = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.safeboot", idx); out->safe_boot = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.storeok", idx); out->store_ok = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "hw.%d.reason", idx);
    strncpy(out->reason, info_str(k, ""), sizeof(out->reason) - 1);
    return true;
}
bool SetEnabled(const char* name, bool on) {
    action("hw.set", 0, on ? 1u : 0u, name, nullptr, nullptr);
    return true;
}
bool Reset(const char* name) {
    action("hw.reset", 0, 0, name, nullptr, nullptr);
    return true;
}
bool StateText(const char* name, char* buf, int cap) {
    St st;
    if (!buf || cap < 8 || !GetState(name, &st)) return false;
    const char* t = st.guard_off ? "On: guard off" :
                    st.safe_boot ? "Not started: safe start or setup" :
                    (st.flag_set && !st.flag_on) ? "Off: boot option kurono.hw is 0" :
                    !st.enabled ? "Off" :
                    st.running ? "Starting now" :
                    st.watching ? "On: on trial until you have used the desktop a little" :
                    st.marked ? "Left off: the last start did not finish" :
                    st.waiting ? "On: tried on a later start" :
                    st.failed ? "Failed" :
                    st.ok ? "On: ran well" :
                    !st.store_ok ? "On: no mark store" : "On: starts at boot";
    strncpy(buf, t, (size_t)cap - 1); buf[cap - 1] = 0;
    return true;
}
}  // namespace HwTrial

// the linux vm
static const VMHost::DistroDesc kAlpine = {
    "alpine", "Alpine Linux", "3.20", "ALPINE  IMG", "INITRD  IMG", "ALPINE  IMG",
    "ALPINE.IMG", 1024, 0, "A small, fast Linux"
};
static const VMHost::DistroDesc kDebian = {
    "debian", "Debian", "12", "DEBIAN  IMG", "INITRD  IMG", "DEBIAN  IMG",
    "DEBIAN.IMG", 2048, 0, "A full desktop Linux"
};
static const VMHost::DistroDesc kOwn = {
    "mylinux", "My Linux", "Your installed Linux", "", "", "MYLINUX IMG",
    "its own partition", 2048, 0, "The Linux already installed on this computer"
};
int VMHost::DistroCount() { return info_int("vm.distro_count", 2); }
const VMHost::DistroDesc* VMHost::GetDistro(int i) {
    if (i == 0) return &kAlpine;
    if (i == 1) return &kDebian;
    if (i == 2) return &kOwn;
    return &kAlpine;   // never a null distro on the page
}
int VMHost::DistroIndex(const char* id) {
    if (id && !strcmp(id, "debian")) return 1;
    if (id && !strcmp(id, "alpine")) return 0;
    if (id && !strcmp(id, "mylinux")) return 2;
    return -1;
}
bool VMHost::Enabled() { return cfg_bool("linux.enabled", info_int("vm.enabled", 1) != 0); }
bool VMHost::DistroFromCmdline() { return info_int("vm.distro_cmdline", 0) != 0; }
// the service switches a running guest and drops kurono.vmdistro when it takes the key
bool VMHost::SelectDistro(const char* id) { return set_key("linux.distro", id); }
int VMHost::SelectedDistro() {
    int k = info_int("vm.distro", 0);
    if (k < 0 || k > 2) k = 0;
    if (info_int("vm.distro_cmdline", 0)) return k;   // the boot flag wins in the kernel: show the same
    const char* d = cfg_get("linux.distro", nullptr);
    if (d && DistroIndex(d) >= 0) return DistroIndex(d);
    return k;
}
uint32_t VMHost::ConfiguredRamMb() {
    int v = cfg_int("linux.ram_mb", info_int("vm.ram_mb", 1024));
    return v > 0 ? (uint32_t)v : 1024;
}
int VMHost::DistroInstalled(int i) {
    char k[24];
    snprintf(k, sizeof(k), "vmd.%d.inst", i);
    return info_int(k, i == 0 ? 0 : 1);
}
bool VMHost::RamFromCmdline() { return info_int("vm.ram_cmdline", 0) != 0; }
void VMHost::AutostartAtBoot() {}
void VMHost::GetInfo(Info* out) {
    if (!out) return;
    static char err[160];   // a whole reason
    memset(out, 0, sizeof(*out));
    out->state = info_int("vm.live_state", info_int("vm.state", 0));
    out->distro = info_int("vm.live_distro", info_int("vm.distro", 0));
    out->uptime_ms = (uint32_t)info_int("vm.uptime", 0);
    out->ram_mb = (uint32_t)info_int("vm.live_ram", 0);
    out->agent = info_int("vm.agent_live", 0) != 0;
    out->start_pending = info_int("vm.start_pending", 0) != 0;
    out->loop_stopped = info_int("vm.loop_stopped", 0) != 0;
    strncpy(err, info_str("vm.error", ""), sizeof(err) - 1);
    out->error = err;
}
void VMHost::Restart() { action("vm.restart", 0, 0, nullptr, nullptr, nullptr); }
bool VMHost::Start(int, uint32_t) { action("vm.start", 0, 0, nullptr, nullptr, nullptr); return true; }
void VMHost::Stop() { action("vm.stop", 0, 0, nullptr, nullptr, nullptr); }
void VMHost::Kill() { action("vm.kill", 0, 0, nullptr, nullptr, nullptr); }
bool VMHost::StopWaitsForBoot() { return info_int("vm.stop_waits", 0) != 0; }
VMHost::State VMHost::GetState() { return (State)info_int("vm.live_state", info_int("vm.state", 0)); }
const char* VMHost::StateName() { return "Stopped"; }
const char* VMHost::DistroName() { return GetDistro(SelectedDistro())->name; }
const char* VMHost::LastError() { return info_str("vm.error", ""); }
uint32_t VMHost::UptimeMs() { return (uint32_t)info_int("vm.uptime", 0); }
uint64_t VMHost::SliceCount() { return 0; }
uint32_t VMHost::Generation() { return (uint32_t)info_int("vm.generation", 0); }
bool VMHost::AgentReady() { return info_int("vm.agent_live", 0) != 0; }
bool VMHost::AgentSend(const char* line) { action("vm.agent", 0, 0, line, nullptr, nullptr); return true; }
int VMHost::AgentLastLine(char*, int) { return 0; }
int VMHost::Exec(const char*, char*, int, uint32_t, int*) { return -1; }
bool VMHost::WaitAgent(uint32_t) { return false; }
int VMHost::Status(char* out, int max) { if (out && max) out[0] = 0; return 0; }
bool VMM::IsSupported() { return info_int("vm.hv", 0) != 0; }
bool Hypervisor::IsAvailable() { return info_int("vm.hv", 0) != 0; }
bool VMM::GuestsAllowed() { return info_int("vm.guests", 1) != 0; }
int DiskLog::GuestImage(const char*, uint64_t*, uint64_t* bytes) {
    if (bytes) *bytes = (uint64_t)info_ll("vm.img_bytes", 0);
    return info_int("vm.img_why", 1);
}
// my linux, through the settings service
bool OwnLinux::Enabled() { return info_int("own.enabled", 1) != 0; }
int  OwnLinux::Count() { return info_int("own.count", 0); }
int  OwnLinux::Chosen() { return info_int("own.chosen", -1); }
bool OwnLinux::WriteThrough() { return cfg_bool("linux.own.write", false) || info_int("own.writetest", 0) != 0; }
bool OwnLinux::WriteTestFlag() { return info_int("own.writetest", 0) != 0; }
bool OwnLinux::Running() { return info_int("own.running", 0) != 0; }
const char* OwnLinux::Note() { return info_str("own.note", ""); }
bool OwnLinux::Get(int i, Found* o) {
    if (!o || i < 0 || i >= Count()) return false;
    memset(o, 0, sizeof(*o));
    char k[32];
    snprintf(k, sizeof(k), "own.%d.name", i); strncpy(o->name, info_str(k, "Linux"), sizeof(o->name) - 1);
    snprintf(k, sizeof(k), "own.%d.partuuid", i); strncpy(o->partuuid, info_str(k, ""), sizeof(o->partuuid) - 1);
    snprintf(k, sizeof(k), "own.%d.kver", i); strncpy(o->kver, info_str(k, ""), sizeof(o->kver) - 1);
    snprintf(k, sizeof(k), "own.%d.why", i); strncpy(o->why, info_str(k, ""), sizeof(o->why) - 1);
    snprintf(k, sizeof(k), "own.%d.partno", i); o->partno = info_int(k, 0);
    snprintf(k, sizeof(k), "own.%d.state", i); o->state = info_int(k, 0);
    snprintf(k, sizeof(k), "own.%d.size", i); o->size_bytes = (uint64_t)info_ll(k, 0);
    snprintf(k, sizeof(k), "own.%d.dirty", i); o->dirty = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "own.%d.hibernated", i); o->hibernated = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "own.%d.stale", i); o->stale_overlay = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "own.%d.has_efi", i); o->has_efi = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "own.%d.efi_matched", i); o->efi_matched = info_int(k, 0) != 0;
    snprintf(k, sizeof(k), "own.%d.efi_dir", i); strncpy(o->efi_dir, info_str(k, ""), sizeof(o->efi_dir) - 1);
    snprintf(k, sizeof(k), "own.%d.efi_why", i); strncpy(o->efi_why, info_str(k, ""), sizeof(o->efi_why) - 1);
    return true;
}
bool OwnLinux::ChoosePart(const char* pu) { action("own.choose", 0, 0, pu, nullptr, nullptr); return true; }
void OwnLinux::SetConfirm(int what, bool on) { (void)what; (void)on; }
bool OwnLinux::Confirm(int what) { (void)what; return false; }
void OwnLinux::StartWith(int what) { action("own.startwith", what, 0, nullptr, nullptr, nullptr); }
const char* OwnLinux::ActionMsg() { return info_str("own.action_msg", ""); }
bool OwnLinux::HasOldOverlay() { return info_int("own.old_overlay", 0) != 0; }
int OwnLinux::DeleteOldOverlay(char* m, int cap) {
    action("own.deleteold", 0, 0, nullptr, nullptr, nullptr);
    if (m && cap > 0) { strncpy(m, "Working...", cap - 1); m[cap - 1] = 0; }
    return 0;
}
bool OwnLinux::EfiInUse() { return info_int("own.efi_in_use", 0) != 0; }

bool OwnLinux::OverlayInfo(uint64_t* b, uint32_t* c) {
    if (b) *b = (uint64_t)info_ll("own.ovl_bytes", 0);
    if (c) *c = 0;
    return info_int("own.ovl_have", 0) != 0;
}
int OwnLinux::DiscardOverlay(char* m, int cap) {
    action("own.discard", 0, 0, nullptr, nullptr, nullptr);
    if (m && cap > 0) { strncpy(m, "Discarding Kurono's changes...", cap - 1); m[cap - 1] = 0; }
    return 0;
}
void OwnLinux::RequestRescan() { action("own.rescan", 0, 0, nullptr, nullptr, nullptr); }
const char* OwnLinux::DiscardMsg() { return info_str("own.discard_msg", ""); }

bool DiskLog::GuestIsPartition(const char*) { return info_int("vm.img_part", 0) != 0; }
const char* DiskLog::GuestPartition(char* guid, int cap, const char** why) {
    static char d[16];
    if (guid && cap > 0) { strncpy(guid, info_str("vm.part_guid", ""), cap - 1); guid[cap - 1] = 0; }
    if (why) *why = info_str("vm.part_why", "");
    strncpy(d, info_str("vm.part_distro", ""), sizeof(d) - 1); d[sizeof(d) - 1] = 0;
    return d[0] ? d : nullptr;
}
int AlpineTerminal::Open() { action("open.alpine", 0, 0, nullptr, nullptr, nullptr); return 0; }

// the clock the Settings page shows (apps/clock_ui.h), over the service
#include <time.h>
#include "../../apps/clock_ui.h"
#include "../../kernel/tz.h"
namespace ClockUI {
// load the zone table the kernel also links, once (apps/clock_ui.h).
static bool ready() {
    extern const uint8_t _binary_tzdb_bin_start[] __attribute__((weak));
    extern const uint8_t _binary_tzdb_bin_end[] __attribute__((weak));
    if (TzDb::Ready()) return true;
    if (!_binary_tzdb_bin_start || !_binary_tzdb_bin_end) return false;
    return TzDb::Init(_binary_tzdb_bin_start,
                      (size_t)(_binary_tzdb_bin_end - _binary_tzdb_bin_start));
}
const char* Zone() { return info_str("clock.zone", ""); }
int Count() { ready(); return TzDb::ZoneCount(); }
const char* NameAt(int i) { ready(); return TzDb::ZoneName(i); }
int FindLike(const char* text, int from) { ready(); return TzDb::FindZoneLike(text, from); }
bool Describe(int i, int32_t* offset, bool* dst, const char** abbr) {
    // the kernel builds the table this app carries, so the zone list needs no
    // service call; only the "now" answer comes from the info snapshot.
    if (!ready()) return false;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return false;
    TzResult r;
    if (!TzDb::LocalFromUtc(i, (int64_t)ts.tv_sec, &r)) return false;
    if (offset) *offset = r.offset;
    if (dst) *dst = r.dst;
    if (abbr) *abbr = r.abbr;
    return true;
}
bool SetZone(const char* name) {
    bool ok = action_ok("clock.zone", 0, name, nullptr);
    SettingsBridge::Refresh();
    return ok;
}
int  ManualMinutes() { return info_int("clock.tz_minutes", 0); }
bool ManualDst() { return info_int("clock.dst", 0) != 0; }
void SetManual(int minutes, bool dst) {
    action("clock.offset", minutes, dst ? 1 : 0, nullptr, nullptr, nullptr);
    SettingsBridge::Refresh();
}
int64_t LocalSeconds() {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec + info_int("clock.off_s", 0);
}
void Now(char* hhmm, int cap, int32_t* offset, bool* dst, const char** abbr) {
    if (hhmm && cap > 1) {
        strncpy(hhmm, info_str("clock.hhmm", "--:--"), (size_t)cap - 1);
        hhmm[cap - 1] = 0;
    }
    if (offset) *offset = info_int("clock.off_s", 0);
    if (dst) *dst = info_int("clock.dst_now", 0) != 0;
    if (abbr) *abbr = info_str("clock.abbr", "UTC");
}
}  // namespace ClockUI

// settings > linux: add Kurono to the installed Linux's GRUB (system/grub_entry).
// The write itself is a privileged action; the service gates it with AdminGate
// and runs it on its gui thread, so the page reads the verdict from the info
// snapshot on a later frame (same as a backup's result).
namespace GrubEntry {
bool Enabled() { return info_int("grub.enabled", 0) != 0; }
bool Write(char* why, int cap) {
    if (why && cap) why[0] = 0;
    action("grub.write", 0, 0, nullptr, nullptr, nullptr);
    return true;
}
int LastResult() { return info_int("grub.result", -1); }
const char* LastWhy() { return info_str("grub.why", ""); }
}  // namespace GrubEntry

// scheduler and kernel-only helpers
bool IntelModeset::GetOutput(uint64_t* phys, int* w, int* h, uint32_t* pitch) {
    if (!info_int("dp.lit", 0)) return false;   // it said yes on every machine: "Intel pipe B, 0 Hz"
    if (phys) *phys = (uint64_t)info_ll("dp.phys", 0);
    if (w) *w = info_int("dp.w", 0);
    if (h) *h = info_int("dp.h", 0);
    if (pitch) *pitch = (uint32_t)info_int("dp.pitch", 0);
    return true;
}
bool Scheduler::IsPreemptiveKernelSchedulerActive() { return false; }
Process* Scheduler::SpawnKernelProcess(const char*, KernelProcessEntry, ProcessPriorityTier, uint32_t, uint32_t) { return nullptr; }
void Scheduler::SleepMs(uint32_t) {}


// Settings > Bluetooth: the kld_bt state and commands through the service
namespace KldBt {
bool GetStatus(BtStatus* out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->enabled = info_int("bt.enabled", 0) != 0;
    out->ready = info_int("bt.ready", 0) != 0;
    out->powered = info_int("bt.powered", 0) != 0;
    out->scanning = info_int("bt.scanning", 0) != 0;
    strncpy(out->local, info_str("bt.0.local", ""), sizeof(out->local) - 1);
    int n = info_int("bt.count", 0);
    if (n < 0) n = 0;
    if (n > 16) n = 16;
    out->dev_count = n;
    for (int i = 0; i < n; i++) {
        BtDevInfo& d = out->devs[i];
        char k[32];
        snprintf(k, sizeof(k), "bt.dev.%d.addr", i); strncpy(d.addr, info_str(k, ""), sizeof(d.addr) - 1);
        snprintf(k, sizeof(k), "bt.dev.%d.name", i); strncpy(d.name, info_str(k, ""), sizeof(d.name) - 1);
        snprintf(k, sizeof(k), "bt.dev.%d.type", i); d.type = (unsigned char)info_int(k, 0);
        snprintf(k, sizeof(k), "bt.dev.%d.rssi", i); d.rssi = (signed char)info_int(k, 0);
        snprintf(k, sizeof(k), "bt.dev.%d.paired", i); d.paired = info_int(k, 0) != 0;
        snprintf(k, sizeof(k), "bt.dev.%d.connected", i); d.connected = info_int(k, 0) != 0;
        snprintf(k, sizeof(k), "bt.dev.%d.battery", i); d.battery = info_int(k, -1);
    }
    out->prompt = info_int("bt.prompt", 0);
    strncpy(out->prompt_addr, info_str("bt.0.prompt_addr", ""), sizeof(out->prompt_addr) - 1);
    strncpy(out->error, info_str("bt.0.error", ""), sizeof(out->error) - 1);
    out->prompt_value = (unsigned)info_int("bt.prompt_value", 0);
    return true;
}
void SetOn(bool on) { action("bt.on", 0, on ? 1u : 0u, nullptr, nullptr, nullptr); SettingsBridge::Refresh(); }
void Power(bool on) { action("bt.power", 0, on ? 1u : 0u, nullptr, nullptr, nullptr); SettingsBridge::Refresh(); }
void Scan(bool on) { action("bt.scan", 0, on ? 1u : 0u, nullptr, nullptr, nullptr); SettingsBridge::Refresh(); }
void Pair(const char* addr) { action("bt.pair", 0, 0, addr ? addr : "", nullptr, nullptr); SettingsBridge::Refresh(); }
void Connect(const char* addr) { action("bt.connect", 0, 0, addr ? addr : "", nullptr, nullptr); SettingsBridge::Refresh(); }
void Forget(const char* addr) { action("bt.forget", 0, 0, addr ? addr : "", nullptr, nullptr); SettingsBridge::Refresh(); }
void Confirm(const char* addr, bool yes) { action("bt.confirm", yes ? 1 : 0, 0, addr ? addr : "", nullptr, nullptr); SettingsBridge::Refresh(); }
void Passkey(const char* addr, unsigned code) { action("bt.passkey", 0, code, addr ? addr : "", nullptr, nullptr); SettingsBridge::Refresh(); }
void Pin(const char* addr, const char* pin) { action("bt.pin", 0, 0, addr ? addr : "", pin ? pin : "", nullptr); SettingsBridge::Refresh(); }
}

// end of file.

// NotificationManager for the ring-3 Settings app (src/ui/notification.h).
// the kernel owns the state; these answer the nt.* info keys and send the nt.* actions of the
// settings service.
namespace {
// the same value in the action's ival and in a[0], so either reading works.
void notif_act(const char* name, int32_t v) {
    int32_t a[4] = { v, 0, 0, 0 };
    action(name, v, 0, nullptr, nullptr, nullptr, a, nullptr, 0);
}
}  // namespace

bool NotificationManager::DoNotDisturb() { return info_int("nt.dnd", 0) != 0; }
bool NotificationManager::DoNotDisturbManual() { return info_int("nt.dndman", 0) != 0; }

void NotificationManager::SetDoNotDisturb(bool on) {
    notif_act("nt.dnd", on ? 1 : 0);
    SettingsBridge::Refresh();
}

void NotificationManager::GetSchedule(Schedule* out) {
    if (!out) return;
    out->enabled = info_int("nt.sched", 0) != 0;
    out->from_min = info_int("nt.from", 1320);
    out->to_min = info_int("nt.to", 420);
    out->allow_errors = info_int("nt.errors", 1) != 0;
}

void NotificationManager::SetSchedule(const Schedule& s) {
    int32_t a[4] = { (s.enabled ? 1 : 0) | (s.allow_errors ? 2 : 0), 0, 0, 0 };
    uint32_t packed = ((uint32_t)s.from_min & 0xFFFFu) | (((uint32_t)s.to_min & 0xFFFFu) << 16);
    int32_t b[4] = { (int32_t)packed, 0, 0, 0 };
    action("nt.sched", a[0], 0, nullptr, nullptr, nullptr, a, b, 0);
    SettingsBridge::Refresh();
}

int NotificationManager::HistoryCount() {
    int n = info_int("nt.count", 0);
    if (n < 0) n = 0;
    if (n > HISTORY_MAX) n = HISTORY_MAX;
    return n;
}

// nt.h.N = app|icon|time|seen|held|title|body, newest first. The service
// replaces '|' inside the texts, so splitting on the first six is exact.
bool NotificationManager::HistoryGet(int i, Record* out) {
    if (!out || i < 0 || i >= HistoryCount()) return false;
    char key[24];
    snprintf(key, sizeof(key), "nt.h.%d", i);
    const char* v = info_str(key, nullptr);
    if (!v) return false;
    char buf[KSS_VAL_MAX];
    strncpy(buf, v, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    char* f[7] = { buf, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
    int nf = 1;
    for (char* p = buf; *p && nf < 7; p++) {
        if (*p == '|') { *p = 0; f[nf++] = p + 1; }
    }
    if (nf < 7) return false;
    memset(out, 0, sizeof(*out));
    strncpy(out->app, f[0], sizeof(out->app) - 1);
    out->icon = (int)strtol(f[1], nullptr, 10);
    out->time = (uint32_t)strtoul(f[2], nullptr, 10);
    out->seen = strtol(f[3], nullptr, 10) != 0;
    out->held = strtol(f[4], nullptr, 10) != 0;
    strncpy(out->title, f[5], sizeof(out->title) - 1);
    strncpy(out->body, f[6], sizeof(out->body) - 1);
    return true;
}

void NotificationManager::HistoryClear() {
    notif_act("nt.clear", 0);
    SettingsBridge::Refresh();
}

int NotificationManager::UnseenCount() { return info_int("nt.unseen", 0); }

void NotificationManager::MarkAllSeen() { notif_act("nt.seen", 0); }

// SearchStats for the ring-3 Settings app (src/ui/search_panel.h): the kernel owns the
// index; these read the search.* info keys and send the search.clear_recents action.
bool SearchStats::Enabled() { return info_int("search.enabled", 1) != 0; }
bool SearchStats::Ready() { return info_int("search.ready", 0) != 0; }
int SearchStats::Files() { return info_int("search.files", 0); }
int SearchStats::Bytes() { return info_int("search.bytes", 0); }
int SearchStats::Recents() { return info_int("search.recents", 0); }
void SearchStats::ClearRecents() {
    int32_t a[4] = { 0, 0, 0, 0 };
    action("search.clear_recents", 0, 0, nullptr, nullptr, nullptr, a, nullptr, 0);
    SettingsBridge::Refresh();
}
// Workspaces for the ring-3 Settings app (src/ui/workspaces.h). The window
// manager owns the model; the Multitasking page reads the ws.* info keys and
// sends the ws.* actions (the contract is in PAIR_NOTES.md). Only the calls the
// page makes exist here; ui/workspaces.cpp is kernel-only.
namespace Workspaces {
int Count() {
    int n = info_int("ws.count", 4);
    return n < 1 ? 1 : (n > MAX ? MAX : n);
}
int Current() {
    int c = info_int("ws.cur", 0);
    return c < 0 ? 0 : (c >= MAX ? MAX - 1 : c);
}
bool AltTabAll() { return info_int("ws.alttab", 0) != 0; }
bool AnimationEnabled() { return info_int("ws.anim", 1) != 0; }
void SetCount(int n) {
    action("ws.count", n, 0, nullptr, nullptr, nullptr);
    SettingsBridge::Refresh();
}
void SetAltTabAll(bool all) {
    action("ws.alttab", 0, all ? 1u : 0u, nullptr, nullptr, nullptr);
    SettingsBridge::Refresh();
}
void SetAnimationEnabled(bool on) {
    action("ws.anim", 0, on ? 1u : 0u, nullptr, nullptr, nullptr);
    SettingsBridge::Refresh();
}
}  // namespace Workspaces

// camera privacy master switch (system/video_dev.cpp through the settings
// service)
namespace VideoDev {
bool Enabled() { return info_int("cam.enabled", 1) != 0; }
void SetEnabled(bool on) {
    action("cam.set", 0, on ? 1u : 0u, nullptr, nullptr, nullptr);
    SettingsBridge::Refresh();
}
int AppCount() { return info_int("cam.app.count", 0); }
bool AppAt(int i, char* path, int cap, int* verdict) {
    char k[48];
    snprintf(k, sizeof(k), "cam.app.%d.path", i);
    const char* p = info_str(k, "");
    if (!p[0]) return false;
    strncpy(path, p, (size_t)(cap - 1));
    path[cap - 1] = 0;
    snprintf(k, sizeof(k), "cam.app.%d.verdict", i);
    if (verdict) *verdict = info_int(k, 0);
    return true;
}
bool SetAppVerdict(const char* path, int verdict) {
    action("cam.app", verdict, 0, path, nullptr, nullptr);
    SettingsBridge::Refresh();
    return true;
}
}  // namespace VideoDev

// microphone privacy master switch (system/mic_privacy.cpp through the
// settings service)
namespace MicPrivacy {
bool Enabled() { return info_int("mic.enabled", 1) != 0; }
void SetEnabled(bool on) {
    action("mic.set", 0, on ? 1u : 0u, nullptr, nullptr, nullptr);
    SettingsBridge::Refresh();
}
int AppCount() { return info_int("mic.app.count", 0); }
bool AppAt(int i, char* path, int cap, int* verdict) {
    char k[48];
    snprintf(k, sizeof(k), "mic.app.%d.path", i);
    const char* p = info_str(k, "");
    if (!p[0]) return false;
    strncpy(path, p, (size_t)(cap - 1));
    path[cap - 1] = 0;
    snprintf(k, sizeof(k), "mic.app.%d.verdict", i);
    if (verdict) *verdict = info_int(k, 0);
    return true;
}
bool SetAppVerdict(const char* path, int verdict) {
    action("mic.app", verdict, 0, path, nullptr, nullptr);
    SettingsBridge::Refresh();
    return true;
}
}  // namespace MicPrivacy

// Settings > Printers: the print service is driven through its files
namespace PrintService {
static int print_read(const char* path, char* out, int max) {
    FILE* f = fopen(path, "r");
    int n = f ? (int)fread(out, 1, (size_t)max - 1, f) : 0;
    if (f) fclose(f);
    out[n > 0 ? n : 0] = 0;
    return n;
}
bool Enabled() { return access("/system/bin/kprintd", F_OK) == 0; }
int  ReadStatus(char* out, int max) { return print_read("/run/kprint/status", out, max); }
bool Command(const char* line) {
    static int seq;
    char path[64];
    snprintf(path, sizeof(path), "/run/kprint/cmd/r%05d%03d", (int)getpid() % 100000, ++seq % 1000);
    FILE* f = fopen(path, "w");
    if (!f) return false;
    fputs(line, f);
    fclose(f);
    return true;
}
bool ReadRequest(char* path, int pn, char* title, int tn) {
    char b[400];
    if (print_read("/run/kprint/request", b, sizeof(b)) <= 0) return false;
    char* t = strchr(b, '\n');
    if (!t) return false;
    *t++ = 0;
    t[strcspn(t, "\n")] = 0;
    snprintf(path, (size_t)pn, "%s", b);
    snprintf(title, (size_t)tn, "%s", t);
    return true;
}
void ClearRequest() { unlink("/run/kprint/request"); }
}  // namespace PrintService

// Settings > Devices / Touchpad: driver rows and Restart (through the settings service).
namespace SettingsDrivers {
int Count() { return info_int("kdrv.count", 0); }
bool Info(int i, char* plain, int pcap, char* family, int fcap, char* device, int dcap,
          char* state, int scap, char* reason, int rcap, bool* can) {
    if (i < 0) return false;
    char k[48];
    snprintf(k, sizeof(k), "kdrv.%d.plain", i);
    const char* v = info_str(k, "");
    if (!v[0]) return false;
    if (plain && pcap > 0) { strncpy(plain, v, (size_t)(pcap - 1)); plain[pcap - 1] = 0; }
    snprintf(k, sizeof(k), "kdrv.%d.family", i); v = info_str(k, "");
    if (family && fcap > 0) { strncpy(family, v, (size_t)(fcap - 1)); family[fcap - 1] = 0; }
    snprintf(k, sizeof(k), "kdrv.%d.device", i); v = info_str(k, "");
    if (device && dcap > 0) { strncpy(device, v, (size_t)(dcap - 1)); device[dcap - 1] = 0; }
    snprintf(k, sizeof(k), "kdrv.%d.state", i); v = info_str(k, "");
    if (state && scap > 0) { strncpy(state, v, (size_t)(scap - 1)); state[scap - 1] = 0; }
    snprintf(k, sizeof(k), "kdrv.%d.reason", i); v = info_str(k, "");
    if (reason && rcap > 0) { strncpy(reason, v, (size_t)(rcap - 1)); reason[rcap - 1] = 0; }
    if (can) { snprintf(k, sizeof(k), "kdrv.%d.can", i); *can = info_int(k, 0) != 0; }
    return true;
}
void Restart(const char* name) { action("kdrv.restart", 0, 0, name ? name : "", nullptr, nullptr); }
bool Busy() { return info_int("kdrv.busy", 0) != 0; }
int  LastStatus() { return info_int("kdrv.last_status", -1); }
void LastMessage(char* out, int cap) {
    if (!out || cap <= 0) return;
    strncpy(out, info_str("kdrv.last_msg", ""), (size_t)(cap - 1)); out[cap - 1] = 0;
}
}  // namespace SettingsDrivers
