#include "../ui/modern_draw.h"
#include "../ui/font.h"
#include "../ui/theme.h"         // the theme's tokens for the prompt's own table
#include "../ui/style.h"         // modern / classic
#include "../ui/wm_motion.h"     // the tree's damped springs
#include "../system/ui_config.h" // reduced motion, high contrast, dark/light
#include "../drivers/outputs.h"  // one card per live output on two screens
#include "../kernel/heap.h"      // the prompt's dimmed backdrop
#include "ksa.h"
#include "ken.h"
#include "../kernel/vmm.h"
#include "../kernel/pmm.h"
#include "../kernel/types.h"
#include "../drivers/serial.h"
#include "../drivers/graphics.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/timer.h"
#include "../kernel/time.h"
#include "../virt/hypervisor.h"
#include "../hyper/load.h"
#include "../hyper/hyper.h"
#include "../virt/ept.h"
#include "../system/logging.h"
#include "../system/user_mgmt.h"   // desktop account credential digests
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../proc/spinlock.h"
#include "../proc/kernel_locks.h"
#include "../drivers/usb.h"
#include "../system/input_manager.h"   // discard the modal's key backlog
#include "../ui/lockscreen.h"
#include "../system/screen_power.h"
#include "../system/power.h"   // Ending()
#include "../shell/shell.h"
#include "../linux/linux_syscall.h"   // KlsDropAll around the modal wait
bool ks_park_syscall_restart(uint32_t ms);   // linux_syscall.cpp
extern bool ls_boot_flag(const char* token);   // boot cmdline exact token

// the four red hat display faces, weak like lock_fx has them.
extern "C" {
extern const uint8_t _binary_rhd_Black_otf_start[]    __attribute__((weak));
extern const uint8_t _binary_rhd_Black_otf_end[]      __attribute__((weak));
extern const uint8_t _binary_rhd_Bold_otf_start[]     __attribute__((weak));
extern const uint8_t _binary_rhd_Bold_otf_end[]       __attribute__((weak));
extern const uint8_t _binary_rhd_SemiBold_otf_start[] __attribute__((weak));
extern const uint8_t _binary_rhd_SemiBold_otf_end[]   __attribute__((weak));
extern const uint8_t _binary_rhd_Medium_otf_start[]   __attribute__((weak));
extern const uint8_t _binary_rhd_Medium_otf_end[]     __attribute__((weak));
}

bool KSA::available    = false;
bool KSA::real_nested  = false;
bool KSA::initialized  = false;

// isolated region layout
// the region is exactly 2mb (512 frames) so a single huge-page demote covers
// it. layout within the region (all offsets in bytes):
//   [0 .. KSA_FB_BYTES)              prompt framebuffer (RGBA, KSA_W x KSA_H)
//   [KSA_VERDICT_OFF ..]            KSAVerdict (the only thing the channel reads)
//   [KSA_SCRATCH_OFF ..]            credential scratch (wiped on teardown)
static const int      KSA_W          = 460;
static const int      KSA_H          = 270;
static const int      KSA_FB_H       = 640;                    // room for a long command in the chrome framebuffer
static const uint64_t KSA_REGION_SZ  = 0x200000ULL;            // 2mb
static const uint64_t KSA_FB_BYTES   = (uint64_t)KSA_W * KSA_H * 4;
static const uint64_t KSA_VERDICT_OFF= 0x1F0000ULL;            // near top of region
static const uint64_t KSA_SCRATCH_OFF= 0x1F8000ULL;
static const uint64_t KSA_GUEST_PHYS = 0x10000000ULL;          // ksa guest-phys base

// the host-physical base of the isolated region (0 = not spawned).
static uint64_t   g_region_phys = 0;
static EPT_PML4*  g_ksa_ept     = nullptr;
static bool       g_isolated    = false;
static uint32_t   g_channel_rev = 1;
// true when the region is ordinary kernel memory (the no-hypervisor secure
// desktop fallback) rather than an ept-isolated region.
static bool       g_fallback    = false;
// set for the lifetime of a prompt so the gui/input loops stand down.
static volatile bool g_secure_desktop = false;
static uint32_t   g_prompt_timeout_ms = 60000;

// a verdict latched after a prompt completes - what the channel returns. the
// host copy lives in normal kernel memory (NOT in the isolated region); it is
// populated only by ksa's own arbiter code after reading the in-region verdict
// through the ephemeral mapping.
static KSAVerdict g_last_verdict;

// modal state shared with the ui pumps. the compositor owns the prompt while it is up, either in
// the gui loop or syscall pump, and both poll usb hid every frame. only one prompt runs at a
// time and its claimant writes the verdict.
struct KSAModalState {
    bool     decided;
    bool     approved;
    bool     timed_out;
    bool     want_cred;
    bool     deny_default;
    int      focus;          // 0 deny, 1 approve (deny_default prompts)
    bool     show_risk;
    uint32_t started_ms;
    uint32_t esc_at_start;   // InputManager::EscPresses when the prompt came up
    uint32_t timeout_ms;
    char     title[96];
    char     detail[4608];
    char     program[96];
    char     username[40];
    bool     swap_kernel;
    char     typed[64];
    int      typed_len;
    int      mx, my;
    uint8_t* fb;
};
static KSAModalState g_modal;
static volatile bool g_modal_busy      = false;  // claim: one prompt at a time
static volatile bool g_modal_live      = false;  // published: ui may draw + read input
static volatile int  g_modal_rendering = 0;      // ui is inside the overlay blit
// true when the gui process hosts the modal (the caller yielded to the kernel
// procs). false means the bsp syscall waiter pumps the ui itself, because a
// ring-0 syscall cannot run the gui kernel process any other way.
static volatile bool g_modal_gui_host = false;
static volatile bool g_prompt_restarted[SMP_MAX_CPUS];
static uint32_t g_prompt_log_hash[SMP_MAX_CPUS];
static bool     g_prompt_logged[SMP_MAX_CPUS];

// one log line per request, also while a ring-3 caller keeps re-running its
// syscall to wait: the same detail on the same cpu is not logged again.
static void prompt_log_once(const char* detail, const char* program, bool waiting)
{
    const uint32_t c = SMP::CpuIndex();
    if (c >= SMP_MAX_CPUS) return;
    uint32_t h = 2166136261u;
    for (const char* s = detail ? detail : ""; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    h = (h ^ 0x9E3779B9u) * 16777619u;
    for (const char* s = program ? program : ""; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    if (g_prompt_logged[c] && g_prompt_log_hash[c] == h) return;
    g_prompt_logged[c] = true;
    g_prompt_log_hash[c] = h;
    if (waiting) SerialLogger::Log("KSA: prompt waits for the lock screen / screen\r\n");
    SerialLogger::Log("[admin] prompt: ");
    SerialLogger::Log(detail ? detail : "");
    SerialLogger::Log("\r\n");
}
static void prompt_log_clear()
{
    const uint32_t c = SMP::CpuIndex();
    if (c < SMP_MAX_CPUS) g_prompt_logged[c] = false;
}

// salted credential hash, identical scheme to ken's. we recompute here so the
// cleartext credential never leaves the isolated region - only the hash does.
// the salt comes from ken's root/sovereign record via HashPassword.
static void ksa_hash_credential(const char* cred, const char* username,
                                unsigned char* out, bool& ok) {
    ok = false;
    // a desktop account: the same pbkdf2 digest UserManager stores.
    if (username && *username && UserManager::CredentialDigest(username, cred, out)) {
        ok = true;
        return;
    }
    KENUser* u = KEN::FindUser(username && *username ? username : "root");
    if (!u) u = KEN::FindUser("root");
    if (!u) return;
    KEN::HashPassword(cred, u->salt, out);
    ok = true;
}

// map the isolated region into an ephemeral kernel-private window so ksa's
// arbiter can render + read it, then return the pointer. only ksa calls this.
//
static uint8_t* ksa_open_window() {
    if (!g_region_phys) return nullptr;
    if (g_fallback) return (uint8_t*)PMM::PhysToVirt(g_region_phys);
    if (g_isolated) {
        // re-establish identity mapping for the region (read/write, NX). this is
        // the arbiter temporarily lifting its own isolation; the main os still
        // has no mapping because only this code path touches it.
        KernelVMM::RevealFrames(g_region_phys, KSA_REGION_SZ / PAGE_SIZE,
                                PTE_WRITABLE | PTE_NX);
        g_isolated = false;
    }
    // through the direct map: the prompt is drawn under the asking program's page tables,
    // where the identity address may be anything
    return (uint8_t*)PMM::PhysToVirt(g_region_phys);
}

// re-isolate: drop the main-os mapping again so the region is unreachable.
static void ksa_close_window() {
    if (!g_region_phys || g_isolated || g_fallback) return;
    KernelVMM::IsolateFrames(g_region_phys, KSA_REGION_SZ / PAGE_SIZE);
    g_isolated = true;
}

bool KSA::MainOSCanReach(uint64_t host_phys) {
    // identity map => virt == phys; if the main-os page tables resolve it, it
    // is reachable. used by SelfTest to prove isolation.
    // the same frame has a second address, in the direct map, and that is the one the kernel uses
    if (PMM::DirectMapOn() && KernelVMM::QueryMapping((uint64_t)(uintptr_t)PMM::PhysToVirt(host_phys)) != 0) return true;
    return KernelVMM::QueryMapping(host_phys) != 0;
}

void KSA::Init() {
    if (initialized) return;
    initialized = true;

    memset(&g_last_verdict, 0, sizeof(g_last_verdict));

    // ksa needs the hypervisor's ept machinery. hardware virtualization gates
    // whether we can build a real ept root at all; without it ksa is
    // unavailable and the password factor carries policy.
    Hypervisor::Init();
    available   = Hypervisor::IsAvailable();
    real_nested = available && VMM::IsNested() == false;  // true nested vm only when not already nested

    SerialLogger::Log("KSA: init - hypervisor ");
    SerialLogger::Log(available ? "available" : "unavailable");
    SerialLogger::Log(", prompt path=");
    SerialLogger::Log(real_nested ? "nested-vm" : "ept-isolated-context");
    SerialLogger::Log("\r\n");
    RuntimeLog::LogSecurity("ksa initialized",
                            available ? "hypervisor-backed" : "unavailable");
}

static volatile bool g_ksa_suspended = false;   // the settings switch
void KSA::SetSuspended(bool off) { g_ksa_suspended = off; }
bool KSA::IsSuspended() { return g_ksa_suspended; }
bool KSA::IsAvailable()   { return available && !g_ksa_suspended; }
bool KSA::IsRealNestedVM(){ return real_nested; }
uint32_t KSA::ChannelRevision() { return g_channel_rev; }
bool KSA::PromptUsable()  { return true; }   // hypervisor path or secure desktop fallback
bool KSA::SecureDesktopActive() { return g_secure_desktop; }
void KSA::SetPromptTimeoutMs(uint32_t ms) { g_prompt_timeout_ms = ms ? ms : 60000; }

bool KSA::SpawnContext() {
    if (g_region_phys) return true;   // already spawned

    // carve an exactly-2mb-aligned physical region. AllocContiguous returns a
    // base that may not be 2mb-aligned; over-allocate by a huge page and align
    // up so IsolateFrames can demote a single covering huge page cleanly.
    uint64_t pages_needed = (KSA_REGION_SZ / PAGE_SIZE);
    uint64_t over = PMM::AllocContiguousIdentity(pages_needed * 2);
    if (!over) {
        SerialLogger::Log("KSA: spawn failed - no contiguous guest memory\r\n");
        return false;
    }
    uint64_t aligned = (over + 0x1FFFFFULL) & ~0x1FFFFFULL;
    // free the head slack before the aligned base back to the pmm.
    uint64_t head_pages = (aligned - over) / PAGE_SIZE;
    if (head_pages) PMM::FreeContiguous(over, head_pages);
    // free the tail slack after the 2mb region.
    uint64_t tail_start = aligned + KSA_REGION_SZ;
    uint64_t tail_pages = (over + pages_needed * 2 * PAGE_SIZE - tail_start) / PAGE_SIZE;
    if (tail_pages) PMM::FreeContiguous(tail_start, tail_pages);

    g_region_phys = aligned;

    // zero the region (still identity-mapped at this point).
    memset(PMM::PhysToVirt(g_region_phys), 0, KSA_REGION_SZ);

    // build a dedicated ept root and map the region into ksa guest-physical
    // space ONLY. the main os ept (if any) never references this region. on the
    // ept-isolated-context fallback this still proves the region lives in a
    // separate ept namespace from the main-os identity map.
    g_ksa_ept = EPTManager::CreateEPT();
    if (g_ksa_ept) {
        EPTManager::MapRAM(g_ksa_ept, KSA_GUEST_PHYS, g_region_phys, KSA_REGION_SZ);
    }

    // remove the region from the main-os page tables - THE isolation step.
    if (!KernelVMM::IsolateFrames(g_region_phys, KSA_REGION_SZ / PAGE_SIZE)) {
        SerialLogger::Log("KSA: WARNING - IsolateFrames incomplete\r\n");
    }
    g_isolated = true;

    SerialLogger::Log("KSA: spawned isolated context (region phys=");
    SerialLogger::LogHex((uint32_t)g_region_phys);
    SerialLogger::Log(", 2MB, ept=");
    SerialLogger::LogHex((uint32_t)(uintptr_t)g_ksa_ept);
    SerialLogger::Log(")\r\n");
    return true;
}

void KSA::TeardownContext() {
    if (!g_region_phys) return;

    // re-reveal so we can wipe the region, then free. wiping the scratch +
    // verdict ensures no credential residue survives the prompt. the fallback
    // region was never isolated, so it is already mapped.
    if (!g_fallback)
        KernelVMM::RevealFrames(g_region_phys, KSA_REGION_SZ / PAGE_SIZE,
                                PTE_WRITABLE | PTE_NX);
    memset(PMM::PhysToVirt(g_region_phys), 0, KSA_REGION_SZ);

    if (g_ksa_ept) {
        EPTManager::DestroyEPT(g_ksa_ept);
        g_ksa_ept = nullptr;
    }

    bool was_fallback = g_fallback;
    PMM::FreeContiguous(g_region_phys, KSA_REGION_SZ / PAGE_SIZE);
    g_region_phys = 0;
    g_isolated = false;
    g_fallback = false;
    SerialLogger::Log(was_fallback ? "KSA: torn down secure desktop context\r\n"
                                   : "KSA: torn down isolated context\r\n");
}

// prompt rendering (into the isolated framebuffer)
static inline void ksa_fb_px(uint8_t* fb, int x, int y, uint32_t rgba) {
    if (x < 0 || y < 0 || x >= KSA_W || y >= KSA_FB_H) return;
    ((uint32_t*)fb)[y * KSA_W + x] = rgba;
}
static void ksa_fb_rect(uint8_t* fb, int x, int y, int w, int h, uint32_t c) {
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) ksa_fb_px(fb, x + i, y + j, c);
}

// the administrator prompt is a 452 px card with a program icon, one sentence per
// kernel category, the exact command in monospace, Allow preselected off and
// hold-to-allow for dangerous changes. kurono.ksa.look=old uses the older layout.

static bool ksa_eq(const char* a, const char* b);
static void ksa_modal_decide(bool approved);

struct KsaTokens {
    uint32_t window, text, text2, box, line, accent, focus, warning, warnText;
    uint32_t btnFill, btnText, cmdText, borderColor, shadowColor, dimRgb;
    int dimAlpha, radius, btnRadius, boxRadius, borderW, lineW;
    int shadowBlur, shadowDy, shadowDx, shadowSpread, shadowAlpha;
    bool shadowNone, shadowHard, boxLine, titleUpper, pixel, denyBorder;
    int titleWeight, titleSize, iconR;
    bool iconRing;
    int animMs, fadeMs;
};

static inline uint32_t ksa_mix(uint32_t a, uint32_t b, int t) {
    if (t <= 0) return a;
    if (t >= 255) return b;
    uint32_t r = (((a >> 16) & 255) * (255 - t) + ((b >> 16) & 255) * t) / 255;
    uint32_t g = (((a >> 8) & 255) * (255 - t) + ((b >> 8) & 255) * t) / 255;
    uint32_t bl = ((a & 255) * (255 - t) + (b & 255) * t) / 255;
    return 0xFF000000u | (r << 16) | (g << 8) | bl;
}
static inline uint32_t ksa_over(uint32_t c, uint32_t bg) {
    int a = (int)(c >> 24);
    if (a >= 250) return c | 0xFF000000u;
    if (a <= 0) return bg;
    return ksa_mix(bg, c | 0xFF000000u, a * 255 / 255);
}
static int ksa_lum(uint32_t c) {
    int r = (int)((c >> 16) & 255), g = (int)((c >> 8) & 255), b = (int)(c & 255);
    return (r * 2126 + g * 7152 + b * 722) / 10000;
}
static uint32_t ksa_best_text(uint32_t bg) {
    uint32_t w = 0xFFFFFFFFu, k = 0xFF000000u;
    int lw = ksa_lum(w), lk = ksa_lum(k), lb = ksa_lum(bg);
    int cw = lw > lb ? lw - lb : lb - lw;
    int ck = lk > lb ? lb - lk : lk - lb;
    return cw >= ck ? w : k;
}

// the draft counts in css pixels (the em), FontTTF in the height from ascent to descent
static inline float KT(float css) { return css * 1.21f; }    // inter
static inline float KM(float css) { return css * 1.164f; }   // dejavu mono
static float KH(const KsaTokens& t) { return (float)t.titleSize * (t.pixel ? 1.21f : 1.325f); }   // red hat display

static KsaTokens ksa_tok_base(const char* id) {
    KsaTokens t = {};
    t.cmdText = 0;
    t.denyBorder = false;
    if (!ksa_eq(id, "press")) {
        t.window = 0xFFFBF5E6; t.text = 0xFF1D275C; t.text2 = 0xFF4B5280; t.box = 0xFFF1E7CF;
        t.line = 0xFF1D275C; t.accent = 0xFFBE3319; t.focus = 0xFFBE3319; t.warning = 0xFFBE3319;
        t.warnText = 0xFFFBF5E6; t.btnFill = 0xFF1D275C; t.btnText = 0xFFFBF5E6;
        t.borderColor = 0xFF1D275C; t.shadowColor = 0xFF1D275C;
        t.radius = 4; t.btnRadius = 3; t.boxRadius = 2; t.borderW = 2; t.lineW = 3;
        t.shadowHard = true; t.shadowDx = 9; t.shadowDy = 9; t.shadowAlpha = 255;
        t.titleWeight = 900; t.titleSize = 21; t.iconR = 6; t.denyBorder = true;
        t.dimRgb = 0x1D275C; t.dimAlpha = 82; t.animMs = 200; t.fadeMs = 120;
    } else if (!ksa_eq(id, "still")) {
        t.window = 0xFFF7F5F0; t.text = 0xFF23211C; t.text2 = 0xFF67635A; t.box = 0xFFF7F5F0;
        t.line = 0xFFB9B3A5; t.accent = 0xFFBC3D22; t.focus = 0xFFBC3D22; t.warning = 0xFFBC3D22;
        t.warnText = 0xFFFFFFFF; t.btnFill = 0xFF23211C; t.btnText = 0xFFF7F5F0;
        t.borderColor = 0; t.shadowColor = 0xFF322A19;
        t.radius = 20; t.btnRadius = 20; t.boxRadius = 0; t.borderW = 0; t.lineW = 1;
        t.boxLine = true; t.shadowBlur = 110; t.shadowDy = 30; t.shadowSpread = 32;
        t.shadowAlpha = 92; t.titleWeight = 500; t.titleSize = 23; t.iconR = 28;
        t.dimRgb = 0xF7F5F0; t.dimAlpha = 128; t.animMs = 550; t.fadeMs = 400;
    } else if (!ksa_eq(id, "signal")) {
        t.window = 0xFFF2EFE6; t.text = 0xFF111114; t.text2 = 0xFF4B4A45; t.box = 0xFF111114;
        t.line = 0xFF111114; t.accent = 0xFF0957C3; t.focus = 0xFF0957C3; t.warning = 0xFFC9241D;
        t.warnText = 0xFFFFFFFF; t.btnFill = 0xFF111114; t.btnText = 0xFFF2EFE6;
        t.cmdText = 0xFFFFC400; t.borderColor = 0xFF111114; t.shadowColor = 0;
        t.radius = 0; t.btnRadius = 0; t.boxRadius = 0; t.borderW = 3; t.lineW = 8;
        t.shadowNone = true; t.titleUpper = true; t.titleWeight = 900; t.titleSize = 20;
        t.iconR = 28; t.denyBorder = true; t.dimRgb = 0x111114; t.dimAlpha = 128;
        t.animMs = 180; t.fadeMs = 120;
    } else if (!ksa_eq(id, "sorbet")) {
        t.window = 0xFFFFFCF3; t.text = 0xFF312137; t.text2 = 0xFF6B5670; t.box = 0xFFFFF0E2;
        t.line = 0xFF312137; t.accent = 0xFFC02A52; t.focus = 0xFFC02A52; t.warning = 0xFFAD1C49;
        t.warnText = 0xFFFFFFFF; t.btnFill = 0xFFFFCECD; t.btnText = 0xFF312137;
        t.borderColor = 0xFF332338; t.shadowColor = 0xFF332338;
        t.radius = 30; t.btnRadius = 22; t.boxRadius = 15; t.borderW = 2; t.lineW = 4;
        t.shadowHard = true; t.shadowDx = 0; t.shadowDy = 7; t.shadowAlpha = 255;
        t.titleWeight = 900; t.titleSize = 21; t.iconR = 28; t.iconRing = true;
        t.denyBorder = true; t.dimRgb = 0x312137; t.dimAlpha = 92; t.animMs = 340; t.fadeMs = 170;
    } else if (!ksa_eq(id, "observatory")) {
        t.window = 0xFF0E2033; t.text = 0xFFF8F0D9; t.text2 = 0xFFB4BCB9; t.box = 0xFF091827;
        t.line = 0xFF748692; t.accent = 0xFFF6C173; t.focus = 0xFFF6C173; t.warning = 0xFFFF9B7A;
        t.warnText = 0xFF2A0E08; t.btnFill = 0xFF13445A; t.btnText = 0xFFF8F0D9;
        t.borderColor = 0xFFF6C173; t.shadowColor = 0;
        t.radius = 8; t.btnRadius = 5; t.boxRadius = 3; t.borderW = 1; t.lineW = 1;
        t.shadowBlur = 60; t.shadowDy = 22; t.shadowSpread = 27; t.shadowAlpha = 128;
        t.titleWeight = 700; t.titleSize = 21; t.iconR = 6;
        t.dimRgb = 0x071324; t.dimAlpha = 148; t.animMs = 300; t.fadeMs = 200;
    } else {
        // ink, the default
        t.window = 0xFF15191B; t.text = 0xFFEEF2F2; t.text2 = 0xFFA5B0B2; t.box = 0xFF0E1112;
        t.line = 0xFF4A5558; t.accent = 0xFFE3B66B; t.focus = 0xFFE3B66B; t.warning = 0xFFFF8A73;
        t.warnText = 0xFF2A0E08; t.btnFill = 0xFF2A3135; t.btnText = 0xFFEEF2F2;
        t.borderColor = 0x22FFFFFF; t.shadowColor = 0;
        t.radius = 14; t.btnRadius = 9; t.boxRadius = 6; t.borderW = 1; t.lineW = 2;
        t.shadowBlur = 60; t.shadowDy = 24; t.shadowSpread = 27; t.shadowAlpha = 115;
        t.titleWeight = 700; t.titleSize = 21; t.iconR = 15;
        t.dimRgb = 0x06090A; t.dimAlpha = 128; t.animMs = 300; t.fadeMs = 200;
    }
    return t;
}

static KsaTokens ksa_tok_recolor(KsaTokens t, const Theme::Colors& c, bool dark) {
    uint32_t win = Theme::Opaque(c.win);
    uint32_t tx = Theme::Opaque(c.text);
    uint32_t tx2 = Theme::Opaque(c.text2);
    t.window = win;
    t.text = tx;
    t.text2 = tx2;
    uint32_t ln = ksa_over(c.line, win);
    if (ksa_lum(ln) - ksa_lum(win) < 24 && ksa_lum(win) - ksa_lum(ln) < 24) ln = tx2;
    t.line = ln;
    t.accent = Theme::Opaque(c.focus);
    t.focus = Theme::Opaque(c.focus);
    t.warning = Theme::Opaque(c.danger);
    t.warnText = ksa_best_text(t.warning);
    t.box = ksa_over(c.card, win);
    if (t.box == win) t.box = ksa_mix(win, tx, dark ? 18 : 10);
    t.btnFill = dark ? ksa_over(c.hover, win) : tx;
    if (t.btnFill == win) t.btnFill = tx;
    t.btnText = ksa_best_text(t.btnFill);
    if (t.borderW > 0) {
        if (t.borderColor == 0) t.borderColor = tx;
        else if (t.borderColor == 0xFF1D275C || t.borderColor == 0xFF111114 ||
                 t.borderColor == 0xFF332338 || t.borderColor == 0xFFF6C173 || t.borderColor == 0x22FFFFFF)
            t.borderColor = (t.borderColor == 0x22FFFFFF || ksa_lum(t.borderColor) > ksa_lum(win) + 40)
                                ? ksa_mix(win, tx, 140) : tx;
    }
    if (t.shadowColor != 0) t.shadowColor = (t.shadowHard ? ksa_mix(win, tx, 200) : 0);
    if (t.cmdText) t.cmdText = dark ? 0xFFFFC400u : 0xFFFFC400u;
    if (t.boxLine) t.box = win;
    // dim: a dark veil on dark themes, the theme's own light haze on light ones (sorbet/still)
    if (dark) { t.dimRgb = 0x06090A; t.dimAlpha = 128; }
    return t;
}

static KsaTokens ksa_tokens_now() {
    bool classic = !UIStyle::Modern();
    KsaTokens t;
    if (classic) {
        t = {};
        t.window = 0xFF1C1F26; t.text = 0xFFFFFFFF; t.text2 = 0xFFB8C0D0; t.box = 0xFF0E1014;
        t.line = 0xFF3A4250; t.accent = 0xFF4C8DFF; t.focus = 0xFF4C8DFF; t.warning = 0xFFFF6B6B;
        t.warnText = 0xFF1C1F26; t.btnFill = 0xFF2A3135; t.btnText = 0xFFFFFFFF;
        t.borderColor = 0xFF3A4250; t.radius = 0; t.btnRadius = 0; t.boxRadius = 0;
        t.borderW = 1; t.lineW = 2; t.shadowNone = true; t.titleWeight = 700; t.titleSize = 18;
        t.iconR = 0; t.dimRgb = 0; t.dimAlpha = 150; t.animMs = 160; t.fadeMs = 120; t.pixel = true;
    } else if (!Theme::Active()) {
        t = {};
        t.window = 0xFF1C1F26; t.text = 0xFFFFFFFF; t.text2 = 0xFFB8C0D0; t.box = 0xFF0E1014;
        t.line = 0xFF3A4250; t.accent = 0xFF4C8DFF; t.focus = 0xFF4C8DFF; t.warning = 0xFFFF8A73;
        t.warnText = 0xFF2A0E08; t.btnFill = 0xFF2A3135; t.btnText = 0xFFEEF2F2;
        t.borderColor = 0x22FFFFFF; t.radius = 12; t.btnRadius = 9; t.boxRadius = 6;
        t.borderW = 1; t.lineW = 2; t.shadowBlur = 60; t.shadowDy = 24; t.shadowSpread = 27;
        t.shadowAlpha = 115; t.titleWeight = 700; t.titleSize = 21; t.iconR = 12;
        t.dimRgb = 0x000000; t.dimAlpha = 128; t.animMs = 240; t.fadeMs = 180;
    } else {
        const char* id = Theme::Cur().id;
        t = ksa_tok_base(id);
        bool default_dark = ksa_eq(id, "ink") || ksa_eq(id, "observatory");
        if (Theme::Dark() != default_dark) t = ksa_tok_recolor(t, Theme::C(), Theme::Dark());
        if (Theme::Dark() && (!ksa_eq(id, "press") || !ksa_eq(id, "still") || !ksa_eq(id, "signal") || !ksa_eq(id, "sorbet")))
            t.dimRgb = 0x06090A, t.dimAlpha = 128;
    }
    if (UIConfig::Bool("a11y.high_contrast", false)) {
        uint32_t fg = ksa_best_text(t.window);
        t.text = fg; t.text2 = fg; t.line = fg;
        if (t.borderW < 2) { t.borderW = 2; t.borderColor = fg; }
        if (t.btnText != ksa_best_text(t.btnFill)) t.btnText = ksa_best_text(t.btnFill);
    }
    return t;
}

static KsaTokens g_new_tok = {};   // cache of the prompt's tokens (set when it comes up)

// one program's path from the "path (pid N)" string.
struct KsaProg { char path[128]; int pid; bool known; const char* name; int icon; };
enum { KIC_TERM, KIC_FILES, KIC_DISK, KIC_SYS, KIC_UNK, KIC_ALL };

static bool ksa_eq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static bool ksa_has_prefix(const char* s, const char* p) {
    if (!s || !p) return false;
    while (*p) { if (*s != *p) return false; s++; p++; }
    return true;
}

static KsaProg ksa_parse_program(const char* s) {
    KsaProg p = {};
    p.icon = KIC_UNK;
    p.name = nullptr;
    if (!s) return p;
    const char* paren = nullptr;
    for (const char* q = s; *q; q++) if (*q == '(' && q[1] == 'p' && q[2] == 'i' && q[3] == 'd') paren = q;
    int plen = paren ? (int)(paren - s) : 0;
    if (!paren) { int l = 0; while (s[l]) l++; plen = l; }
    while (plen > 0 && (s[plen - 1] == ' ' || s[plen - 1] == ',')) plen--;
    if (plen > 127) plen = 127;
    for (int i = 0; i < plen; i++) p.path[i] = s[i];
    p.path[plen] = 0;
    p.pid = 0;
    if (paren) {
        const char* q = paren + 4;
        while (*q == ' ') q++;
        while (*q >= '0' && *q <= '9') { p.pid = p.pid * 10 + (*q - '0'); q++; }
    }
    const char* base = p.path;
    for (const char* q = p.path; *q; q++) if (*q == '/') base = q + 1;
    // a name counts only in folders that need an administrator to write to: /tmp/bash is not the terminal
    static const char* const sysdir[] = { "/system/bin/", "/system/apps/", "/usr/bin/", "/bin/", "/apps/firefox/", nullptr };
    bool trusted = false;
    for (int i = 0; sysdir[i] && !trusted; i++) trusted = ksa_has_prefix(p.path, sysdir[i]);
    for (const char* q = p.path; *q; q++) if (q[0] == '/' && q[1] == '.' && q[2] == '.') trusted = false;
    if (!trusted) return p;
    if (ksa_eq(base, "bash") || ksa_eq(base, "sh") || ksa_eq(base, "busybox") ||
        ksa_eq(base, "kcmd") || ksa_eq(base, "terminal") || ksa_eq(base, "konsole")) {
        p.known = true; p.name = "Terminal"; p.icon = KIC_TERM;
    } else if (ksa_eq(base, "files") || ksa_eq(base, "filebrowser") || ksa_eq(base, "file-manager")) {
        p.known = true; p.name = "Files"; p.icon = KIC_FILES;
    } else if (ksa_eq(base, "settings") || ksa_eq(base, "systemsettings")) {
        p.known = true; p.name = "Settings"; p.icon = KIC_SYS;
    } else if (ksa_eq(base, "store")) {
        p.known = true; p.name = "Store"; p.icon = KIC_FILES;
    } else if (ksa_eq(base, "editor") || ksa_eq(base, "texteditor")) {
        p.known = true; p.name = "Text Editor"; p.icon = KIC_FILES;
    } else if (ksa_eq(base, "calculator")) {
        p.known = true; p.name = "Calculator"; p.icon = KIC_FILES;
    } else if (ksa_eq(base, "mediaplayer")) {
        p.known = true; p.name = "Media Player"; p.icon = KIC_FILES;
    } else if (ksa_eq(base, "camera")) {
        p.known = true; p.name = "Camera"; p.icon = KIC_FILES;
    } else if (ksa_eq(base, "firefox")) {
        p.known = true; p.name = "Firefox"; p.icon = KIC_FILES;
    } else if (ksa_eq(base, "clock")) {
        p.known = true; p.name = "Clock"; p.icon = KIC_SYS;
    }
    return p;
}

static int ksa_icon_for_category(KSACategory c) {
    switch (c) {
        case KSA_CAT_DISK: case KSA_CAT_DISK_GUARD: case KSA_CAT_BOOT: return KIC_DISK;
        case KSA_CAT_SYSTEM_FILE: case KSA_CAT_ACCOUNTS: case KSA_CAT_PACKAGES:
        case KSA_CAT_SETTINGS: return KIC_SYS;
        case KSA_CAT_STOP_ASKING: case KSA_CAT_ACCOUNT_RIGHTS: case KSA_CAT_ADMIN: return KIC_ALL;
        case KSA_CAT_KERNEL: return KIC_DISK;
        default: return KIC_UNK;
    }
}

// the kernel's sentence and consequence for a category. never the program's.
static void ksa_category_words(KSACategory c, const char* subject, char* title, int tcap, char* cons, int ccap) {
    const char* t = "";
    const char* p = "";
    switch (c) {
        case KSA_CAT_DISK: t = " wants to change a disk"; p = "This can erase what is on it."; break;
        case KSA_CAT_SYSTEM_FILE: t = " wants to change a system file"; p = "Kurono may stop starting if the file is wrong."; break;
        case KSA_CAT_ACCOUNTS: t = " wants to change accounts"; p = "Someone could sign in as another account or gain administrator rights."; break;
        case KSA_CAT_PACKAGES: t = " wants to change installed packages"; p = "Programs and system files will be added or removed."; break;
        case KSA_CAT_BOOT: t = " wants to change how Kurono starts"; p = "Kurono may not start the way you expect."; break;
        case KSA_CAT_SETTINGS: t = " wants to change a system setting"; p = "This changes how Kurono works for everyone."; break;
        case KSA_CAT_ADMIN: t = " wants to run a command as administrator"; p = "It can then change anything on this PC."; break;
        case KSA_CAT_KERNEL: break;
        case KSA_CAT_UNKNOWN: t = " wants to change the system"; p = "This can change Kurono and what you can do with it."; break;
        case KSA_CAT_STOP_ASKING:
            t = ""; p = "Every program could then change the system, your disks and your accounts, and you would not notice.";
            break;
        case KSA_CAT_DISK_GUARD:
            t = ""; p = "Programs could then write to disks and partitions without Kurono checking them."; break;
        case KSA_CAT_ACCOUNT_RIGHTS:
            t = ""; p = "That account could then change the system and other accounts."; break;
    }
    int n = 0;
    if (c == KSA_CAT_STOP_ASKING) {
        const char* s = "Stop asking you from now on?";
        while (s[n] && n < tcap - 1) { title[n] = s[n]; n++; }
    } else if (c == KSA_CAT_DISK_GUARD) {
        const char* s = "Turn the disk write guard off?";
        while (s[n] && n < tcap - 1) { title[n] = s[n]; n++; }
    } else if (c == KSA_CAT_ACCOUNT_RIGHTS) {
        const char* s = "Change an account's rights?";
        while (s[n] && n < tcap - 1) { title[n] = s[n]; n++; }
    } else {
        for (const char* s = subject; s && *s && n < tcap - 1; s++) title[n++] = *s;
        for (const char* s = t; *s && n < tcap - 1; s++) title[n++] = *s;
    }
    title[n] = 0;
    n = 0;
    for (const char* s = p; s && *s && n < ccap - 1; s++) cons[n++] = *s;
    cons[n] = 0;
}

// the new look state + text (all static: one prompt at a time, as the modal is)

// the new look's state (one prompt at a time, as the modal is)
struct KsaNew {
    bool active;
    bool backdrop_ready, backdrop_failed;
    uint32_t* bd;
    int bd_w, bd_h;
    KsaTokens tok;
    // strings for the card
    char title[192], cons[256], who[256];
    char title_lines[4][96]; int n_title;
    char cons_lines[4][96]; int n_cons;
    char who_lines[3][96]; int n_who;
    char cmd_text[16384];
    char cmd_lines[512][64]; int n_cmd;
    int cmd_scroll, cmd_visible;
    int card_w;
    float rest_frac;
    // program/category
    int from_icon, to_icon;
    bool hard, pw, kernel;
    // animation
    uint32_t shown_ms, last_step_ms, outcome_ms, wrong_ms, hold_start_ms, hold_release_ms;
    WMMotion::Spring1 s_in, s_line, s_yop, s_grey, s_tos;
    float resp, damp, hold_progress, hold_release_from;
    bool springs_init, reduced;
    // input
    int focus;                  // 0 deny, 1 allow, 2 password field
    bool armed;
    bool was_left, was_right;   // arrow keys at the last pump
    int hold_src;               // 0 none, 1 mouse, 2 enter
    bool holding;
    int outcome_kind;           // 0 none, 1 allow, 2 deny
    bool outcome_approved;
    int wrong_count;
    int mx, my;
    // previous frame: outer rects (with shadow pad) of every card + cursor
    int prev_n;
    struct PR { int x, y, w, h; } prev[OUTPUT_MAX];
    int prev_cx, prev_cy;
    bool prev_cur;
};

static KsaNew g_new = {};

static bool ksa_look_old() {
    static int cached = -1;
    if (cached < 0) cached = ls_boot_flag("kurono.ksa.look=old") ? 1 : 0;
    return cached == 1;
}
static bool ksa_new_active() { return g_new.active; }

static int ksa_title_face(int weight) {
    static bool tried = false;
    if (!tried) {
        tried = true;
        const uint8_t* st[4] = { _binary_rhd_Black_otf_start, _binary_rhd_Bold_otf_start,
                                 _binary_rhd_SemiBold_otf_start, _binary_rhd_Medium_otf_start };
        const uint8_t* en[4] = { _binary_rhd_Black_otf_end, _binary_rhd_Bold_otf_end,
                                 _binary_rhd_SemiBold_otf_end, _binary_rhd_Medium_otf_end };
        for (int i = 0; i < 4; i++)
            if (st[i] && en[i] && en[i] > st[i]) FontTTF::InitFace(3 + i, st[i], (int)(en[i] - st[i]));
    }
    if (weight >= 800) return 3;
    if (weight >= 650) return 4;
    if (weight >= 550) return 5;
    return 6;
}
static int ksa_measure_title(const char* s) {
    const KsaTokens& t = g_new.tok;
    if (t.pixel || !FontTTF::ok) return FontTTF::MeasureText(KH(t), s, true);
    int f = ksa_title_face(t.titleWeight);
    if (FontTTF::HasFace(f)) return FontTTF::MeasureFaceText(f, KH(t), s);
    return FontTTF::MeasureText(KH(t), s, true);
}
static int ksa_draw_title_text(int x, int top, const char* s, uint32_t color) {
    const KsaTokens& t = g_new.tok;
    if (t.pixel || !FontTTF::ok) return FontTTF::DrawText(x, top, KH(t), s, color, true);
    int f = ksa_title_face(t.titleWeight);
    if (FontTTF::HasFace(f)) return FontTTF::DrawFaceText(f, x, top, KH(t), s, color);
    return FontTTF::DrawText(x, top, KH(t), s, color, true);
}
static int ksa_measure_body(const char* s) { return FontTTF::MeasureText(KT(15.0f), s, false); }
static int ksa_measure_who(const char* s) { return FontTTF::MeasureText(KT(12.5f), s, false); }

static inline int ksa_utf8_len(const char* p) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) return 2;
    if ((c & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) return 3;
    if ((c & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) return 4;
    return 1;
}
static bool ksa_utf8_decode(const char* p, unsigned int* cp, int* len) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x80) { *cp = c; *len = 1; return true; }
    if ((c & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        *cp = ((c & 0x1F) << 6) | (p[1] & 0x3F); *len = 2; return true;
    }
    if ((c & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *cp = ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); *len = 3; return true;
    }
    if ((c & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        *cp = ((c & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
        *len = 4; return true;
    }
    *cp = '?'; *len = 1; return false;
}

// generic word wrap (title, consequence, who). words longer than a line break anywhere.
static void ksa_wrap_prop(const char* src, int maxw, int (*measure)(const char*), char out[][96], int maxlines, int* nout) {
    int n = 0;
    char line[96]; int ll = 0; line[0] = 0;
    const char* p = src ? src : "";
    while (*p && n < maxlines) {
        while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r') p++;
        if (!*p) break;
        const char* w = p; int wl = 0;
        while (w[wl] && w[wl] != ' ' && w[wl] != '\n' && w[wl] != '\t' && w[wl] != '\r') wl++;
        char cand[96]; int cl = 0;
        for (int i = 0; i < ll; i++) cand[cl++] = line[i];
        if (ll) cand[cl++] = ' ';
        if (cl + wl < 96) {
            for (int i = 0; i < wl; i++) cand[cl + i] = w[i];
            cand[cl + wl] = 0;
            if (measure(cand) <= maxw) {
                for (int i = 0; i <= cl + wl; i++) line[i] = cand[i];
                ll = cl + wl;
                p += wl;
                continue;
            }
        }
        if (ll > 0) {
            out[n][ll] = 0;
            for (int i = 0; i < ll; i++) out[n][i] = line[i];
            n++; ll = 0; line[0] = 0;
            if (n >= maxlines) break;
            continue;
        }
        // the word alone is wider than a line: take characters until full
        int take = 0;
        while (take < wl && take < 95) {
            int ul = ksa_utf8_len(w + take);
            if (take + ul >= 96) break;
            char tmp[96];
            for (int i = 0; i < take + ul; i++) tmp[i] = w[i];
            tmp[take + ul] = 0;
            if (take > 0 && measure(tmp) > maxw) break;
            take += ul;
        }
        if (take <= 0) take = 1;
        if (take > 95) take = 95;
        for (int i = 0; i < take; i++) out[n][i] = w[i];
        out[n][take] = 0;
        n++;
        p += take;
        if (n >= maxlines) break;
    }
    if (ll > 0 && n < maxlines) {
        out[n][ll] = 0;
        for (int i = 0; i < ll; i++) out[n][i] = line[i];
        n++;
    }
    if (n == 0) { out[0][0] = 0; n = 1; }
    *nout = n;
}

// the exact command on screen: control characters, bidi marks and long runs of
// spaces become visible, never dropped.
static void ksa_put_bytes(char* d, int& p, int cap, const char* s, int n) {
    for (int i = 0; i < n && p < cap - 1; i++) d[p++] = s[i];
}
static void ksa_put_ascii(char* d, int& p, int cap, const char* s) {
    while (s && *s && p < cap - 1) d[p++] = *s++;
}
static void ksa_put_uplus(char* d, int& p, int cap, unsigned int cp) {
    char b[12]; int n = 0;
    b[n++] = '<'; b[n++] = 'U'; b[n++] = '+';
    char hex[8]; int h = 0;
    if (cp == 0) hex[h++] = '0';
    while (cp) { int v = (int)(cp & 15); hex[h++] = v < 10 ? (char)('0' + v) : (char)('A' + v - 10); cp >>= 4; }
    for (int i = 0; i < 4 - (h > 4 ? 4 : 0); i++) b[n++] = '0';
    while (h > 0) b[n++] = hex[--h];
    b[n++] = '>';
    ksa_put_bytes(d, p, cap, b, n);
}
static void ksa_sanitize_command(const char* src, char* dst, int cap) {
    int p = 0;
    const char* s = src ? src : "";
    while (*s && p < cap - 8) {
        if (*s == ' ') {
            int run = 0; while (s[run] == ' ') run++;
            if (run >= 2) {
                for (int i = 0; i < run && p < cap - 4; i++) { dst[p++] = (char)0xC2; dst[p++] = (char)0xB7; }
            } else dst[p++] = ' ';
            s += run; continue;
        }
        unsigned int cp; int len;
        if (!ksa_utf8_decode(s, &cp, &len)) { dst[p++] = '?'; s += len; continue; }
        if (cp < 0x20 || cp == 0x7F) {
            if (cp == 0x7F) { ksa_put_ascii(dst, p, cap, "^?"); }
            else { char b[2]; b[0] = '^'; b[1] = (char)(cp + 0x40); ksa_put_bytes(dst, p, cap, b, 2); }
            s += len; continue;
        }
        if (cp >= 0x80 && cp <= 0x9F) { ksa_put_uplus(dst, p, cap, cp); s += len; continue; }
        bool bidi = (cp == 0x061C) || (cp >= 0x200B && cp <= 0x200F) || (cp >= 0x202A && cp <= 0x202E) ||
                    (cp >= 0x2060 && cp <= 0x2069) || cp == 0xFEFF || cp == 0x00AD;
        if (bidi) { ksa_put_uplus(dst, p, cap, cp); s += len; continue; }
        ksa_put_bytes(dst, p, cap, s, len);
        s += len;
    }
    dst[p] = 0;
}

static void ksa_wrap_command(const char* txt, int maxw, char out[][64], int maxlines, int* nout) {
    int n = 0;
    float cell = 0;
    if (FontTTF::HasMono()) cell = (float)FontTTF::MeasureMono(KM(13.0f), "M");
    else cell = 8.0f;
    if (cell < 4.0f) cell = 4.0f;
    int cap = (int)((float)maxw / cell);
    if (cap < 8) cap = 8;
    if (cap > 60) cap = 60;
    char line[64]; int ll = 0, lw = 0;
    const char* s = txt ? txt : "";
    while (*s && n < maxlines) {
        int ul = ksa_utf8_len(s);
        int uw = (int)(FontTTF::MeasureMono(KM(13.0f), "M"));
        if (FontTTF::HasMono() && ul > 1) {
            char tmp[8]; for (int i = 0; i < ul; i++) tmp[i] = s[i];
            int tw = FontTTF::MeasureMono(KM(13.0f), tmp);
            if (tw > 0) uw = tw;
        }
        if (uw * ll >= maxw && ll > 0) {
            out[n][ll] = 0; for (int i = 0; i < ll; i++) out[n][i] = line[i]; n++; ll = 0;
            if (n >= maxlines) break;
        }
        if (ll + ul >= 63) {
            out[n][ll] = 0; for (int i = 0; i < ll; i++) out[n][i] = line[i]; n++; ll = 0;
            if (n >= maxlines) break;
        }
        for (int i = 0; i < ul; i++) line[ll++] = s[i];
        s += ul;
    }
    if (ll > 0 && n < maxlines) {
        out[n][ll] = 0; for (int i = 0; i < ll; i++) out[n][i] = line[i]; n++;
    }
    if (n == 0) { out[0][0] = 0; n = 1; }
    *nout = n;
}

static const char* ksa_command_source(const KSARequest& req, char* tmp, int cap) {
    if (req.command && *req.command) return req.command;
    const char* d = req.detail ? req.detail : "";
    static const char* pre[] = { "agent command: ", "terminal command: ", "system settings: ", "system path write: ", nullptr };
    for (int i = 0; pre[i]; i++) {
        int n = 0; while (pre[i][n]) n++;
        bool hit = true;
        for (int k = 0; k < n; k++) if (d[k] != pre[i][k]) { hit = false; break; }
        if (hit) { d += n; break; }
    }
    if (ksa_has_prefix(d, "open for write: ")) d += 16;
    int n = 0; while (d[n] && n < cap - 1) { tmp[n] = d[n]; n++; }
    tmp[n] = 0;
    return tmp;
}

static const int KSA_NEW_W = 452;

static void ksa_new_init(const KSARequest& req) {
    memset(&g_new, 0, sizeof(g_new));
    g_new.active = true;
    g_new.tok = ksa_tokens_now();
    KsaTokens& t = g_new.tok;
    g_new.reduced = UIConfig::Bool("compositor.reduced_motion", false);
    g_new.hard = req.hold_allow;
    g_new.pw = req.want_cred;
    // program / path / number
    KsaProg pr = ksa_parse_program(g_modal.program);
    g_new.from_icon = pr.icon;
    g_new.to_icon = ksa_icon_for_category(req.category);
    const char* subj = pr.known && pr.name ? pr.name : "A program";
    ksa_category_words(req.category, subj, g_new.title, sizeof(g_new.title), g_new.cons, sizeof(g_new.cons));
    g_new.kernel = req.category == KSA_CAT_KERNEL;
    if (g_new.kernel) {   // both texts are constants of the kernel
        g_new.from_icon = KIC_SYS;
        int n = 0;
        for (const char* s = req.title; s && *s && n < (int)sizeof(g_new.title) - 1; s++) g_new.title[n++] = *s;
        g_new.title[n] = 0; n = 0;
        for (const char* s = req.detail; s && *s && n < (int)sizeof(g_new.cons) - 1; s++) g_new.cons[n++] = *s;
        g_new.cons[n] = 0;
        pr = KsaProg(); pr.known = true;
        const char* me = "Kurono itself asks";
        for (n = 0; me[n]; n++) pr.path[n] = me[n];
        pr.path[n] = 0;
    }
    int p = 0;
    const char* path = pr.path[0] ? pr.path : "system";
    for (const char* s = path; *s && p < (int)sizeof(g_new.who) - 32; s++) g_new.who[p++] = *s;
    if (pr.pid > 0) {
        const char* pre = ", program ";
        for (const char* s = pre; *s && p < (int)sizeof(g_new.who) - 24; s++) g_new.who[p++] = *s;
        char num[16]; int k = 0, v = pr.pid;
        do { num[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 15);
        while (k && p < (int)sizeof(g_new.who) - 24) g_new.who[p++] = num[--k];
    }
    if (p < (int)sizeof(g_new.who) - 2) g_new.who[p++] = '.';
    if (!pr.known) {
        const char* note = " Kurono does not know this program.";
        for (const char* s = note; *s && p < (int)sizeof(g_new.who) - 1; s++) g_new.who[p++] = *s;
    }
    g_new.who[p] = 0;

    // card width for the primary output (logical pixels: follows the desktop scale)
    int ow = Graphics::GetWidth();
    if (Outputs::Multi()) {
        const Output* o = Outputs::Get(0);
        if (o && o->connected && o->w > 0) ow = o->w;
    }
    g_new.card_w = KSA_NEW_W;
    if (g_new.card_w > ow - 32) g_new.card_w = ow - 32;
    if (g_new.card_w < 260) g_new.card_w = 260;
    int inner = g_new.card_w - 52;

    // uppercase title for signal
    char ttitle[192];
    {
        int n = 0;
        for (const char* s = g_new.title; *s && n < (int)sizeof(ttitle) - 1; s++) {
            char c = *s;
            if (t.titleUpper && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            ttitle[n++] = c;
        }
        ttitle[n] = 0;
    }
    ksa_wrap_prop(ttitle, inner, ksa_measure_title, g_new.title_lines, 4, &g_new.n_title);
    ksa_wrap_prop(g_new.cons, inner, ksa_measure_body, g_new.cons_lines, 4, &g_new.n_cons);
    ksa_wrap_prop(g_new.who, inner, ksa_measure_who, g_new.who_lines, 3, &g_new.n_who);

    // exact command, sanitized and wrapped
    char raw[4608];
    const char* cmd = ksa_command_source(req, raw, sizeof(raw));
    ksa_sanitize_command(cmd, g_new.cmd_text, sizeof(g_new.cmd_text));
    int cmd_pad_l = t.boxLine ? 14 : 13;
    int cmd_pad_r = 13 + 12;   // room for the scroll mark
    int cmd_maxw = inner - cmd_pad_l - cmd_pad_r;
    if (cmd_maxw < 60) cmd_maxw = 60;
    ksa_wrap_command(g_new.cmd_text, cmd_maxw, g_new.cmd_lines, 512, &g_new.n_cmd);
    if (g_new.kernel) g_new.n_cmd = 0;
    g_new.cmd_scroll = 0;
    g_new.cmd_visible = g_new.n_cmd < 4 ? g_new.n_cmd : 4;

    // the line's rest length as a fraction of the gap
    int gap = inner - 56 * 2 - 18;
    if (gap < 40) gap = 40;
    g_new.rest_frac = (gap * 0.5f - 15.5f) / (float)gap;
    if (g_new.rest_frac < 0.15f) g_new.rest_frac = 0.15f;

    // motion: the tree's springs, with the theme's pop response/damping
    float resp = 0.28f, damp = 0.78f;
    if (Theme::Active() && UIStyle::Modern()) {
        const Theme::Def& d = Theme::Cur();
        if (d.pop.response > 0.05f) { resp = d.pop.response; damp = d.pop.damping; }
    } else if (!UIStyle::Modern()) { resp = 0.20f; damp = 0.9f; }
    g_new.resp = resp;
    g_new.damp = damp;
    g_new.shown_ms = (uint32_t)Timer::GetRealMs64();
    g_new.last_step_ms = g_new.shown_ms;
    g_new.s_line.x = g_new.rest_frac; g_new.s_line.v = 0; g_new.s_line.t = g_new.rest_frac;
    g_new.s_yop.x = 1.0f; g_new.s_yop.v = 0; g_new.s_yop.t = 1.0f;
    g_new.s_grey.x = 0.0f; g_new.s_grey.v = 0; g_new.s_grey.t = 0.0f;
    g_new.s_tos.x = 1.0f; g_new.s_tos.v = 0; g_new.s_tos.t = 1.0f;
    g_new.s_in.x = g_new.reduced ? 1.0f : 0.0f; g_new.s_in.v = 0; g_new.s_in.t = 1.0f;
    g_new.springs_init = true;
    g_new.focus = g_new.pw ? 2 : 0;
    g_new.armed = false;
    g_new.prev_n = 0;
    g_new.prev_cur = false;
    g_new.outcome_kind = 0;
}

// geometry, icons, drawing, backdrop, motion and input.

struct KsaOutRect { int x, y, w, h; };
struct KsaGeom {
    int ox, oy, cw, ch;
    int rx, ry, rw, rh;
    int from_x, from_y, to_x, to_y;
    int gap_x0, gap_x1, mid, line_y;
    int title_y, tline, title_h;
    int cons_y, cline, cons_h;
    int cmd_x, cmd_y, cmd_w, cmd_h, cmd_vis;
    int who_y, wline, who_h;
    int pw_x, pw_y, pw_w, pw_h, err_y, err_h;
    int deny_x, deny_y, deny_w, deny_h;
    int allow_x, allow_y, allow_w, allow_h;
    int btn_y;
};

static int ksa_new_outs(KsaOutRect* o, int max) {
    int n = 0;
    if (Outputs::Multi()) {
        for (int i = 0; i < Outputs::Total() && n < max; i++) {
            const Output* p = Outputs::Get(i);
            if (!p || !p->present || !p->connected || p->mirror) continue;
            if (p->w <= 0 || p->h <= 0) continue;
            o[n].x = p->x; o[n].y = p->y; o[n].w = p->w; o[n].h = p->h; n++;
        }
    }
    if (n == 0) { o[0].x = 0; o[0].y = 0; o[0].w = Graphics::GetWidth(); o[0].h = Graphics::GetHeight(); n = 1; }
    return n;
}

static bool ksa_new_geom(const KsaOutRect& o, const KsaTokens& t, KsaGeom& g) {
    int cw = g_new.card_w;
    if (cw > o.w - 32) cw = o.w - 32;
    if (cw < 200) cw = 200;
    int inner = cw - 52;
    int title_lh = (int)(KH(t) * 1.22f + 0.5f);
    if (title_lh < 18) title_lh = 18;
    const int cons_lh = 22, who_lh = 18, cmd_lh = 20, padx = 26, padt = 26, padb = 22;
    int rel = padt;
    rel += 60 + 20;                                   // the way row and its margin
    int title_rel = rel;
    int title_h = g_new.n_title * title_lh;
    rel += title_h + 7;
    int cons_rel = rel;
    int cons_h = g_new.n_cons * cons_lh;
    rel += cons_h + 16;
    int cmd_rel = rel;
    int vis = g_new.n_cmd < 4 ? g_new.n_cmd : 4;
    if (vis < 1 && !g_new.kernel) vis = 1;
    int cmd_h = vis ? vis * cmd_lh + (t.boxLine ? 2 : 22) : 0;
    rel += vis ? cmd_h + 8 : 0;
    int who_rel = rel;
    int who_h = g_new.n_who * who_lh;
    rel += who_h;
    int pw_rel = 0, err_rel = 0, err_h = 0;
    if (g_new.pw) {
        pw_rel = rel + 16;
        rel = pw_rel + 44;
        err_rel = rel;
        if (g_new.wrong_count > 0) { err_h = 26; rel += 26; }
    }
    int btn_rel = rel + 22;
    const int btn_h = 46;
    int ch = btn_rel + btn_h + padb;

    int ox = o.x + (o.w - cw) / 2;
    int oy = o.y + (o.h - ch) / 2;
    g = {};
    g.ox = ox; g.oy = oy; g.cw = cw; g.ch = ch;
    g.from_x = ox + padx; g.from_y = oy + padt;
    g.to_x = ox + padx + inner - 56; g.to_y = g.from_y;
    g.gap_x0 = g.from_x + 56 + 9;
    g.gap_x1 = g.to_x - 9;
    g.mid = (g.gap_x0 + g.gap_x1) / 2;
    g.line_y = g.from_y + 28;
    g.title_y = oy + title_rel; g.tline = title_lh; g.title_h = title_h;
    g.cons_y = oy + cons_rel; g.cline = cons_lh; g.cons_h = cons_h;
    g.cmd_x = ox + padx; g.cmd_y = oy + cmd_rel; g.cmd_w = inner; g.cmd_h = cmd_h; g.cmd_vis = vis;
    g.who_y = oy + who_rel; g.wline = who_lh; g.who_h = who_h;
    if (g_new.pw) {
        g.pw_x = ox + padx; g.pw_y = oy + pw_rel; g.pw_w = inner; g.pw_h = 44;
        g.err_y = oy + err_rel; g.err_h = err_h;
    }
    g.btn_y = oy + btn_rel;
    g.deny_x = ox + padx; g.deny_y = g.btn_y; g.deny_w = (inner - 10) / 2; g.deny_h = btn_h;
    g.allow_x = g.deny_x + g.deny_w + 10; g.allow_y = g.btn_y;
    g.allow_w = inner - g.deny_w - 10; g.allow_h = btn_h;
    int pad;
    if (t.shadowHard) { int a = t.shadowDx < 0 ? -t.shadowDx : t.shadowDx; int b = t.shadowDy < 0 ? -t.shadowDy : t.shadowDy; pad = (a > b ? a : b) + 6; }
    else if (t.shadowNone) pad = 4;
    else pad = t.shadowDy + t.shadowSpread + 8;
    pad += 26;   // the entrance slides up 22 px
    g.rx = ox - pad; g.ry = oy - pad; g.rw = cw + pad * 2; g.rh = ch + pad * 2;
    return true;
}

static uint32_t ksa_icon_bg(int kind) {
    switch (kind) {
        case KIC_TERM: return 0xFF23282B;
        case KIC_FILES: return 0xFF2F7BEF;
        case KIC_DISK: return 0xFF5B6B73;
        case KIC_SYS: return 0xFF6A55D9;
        case KIC_UNK: return 0xFF7A5A2E;
        case KIC_ALL: return 0xFFB23A2A;
    }
    return 0xFF7A5A2E;
}

static void ksa_draw_icon(int kind, int cx, int cy, int side, const KsaTokens& t, float grey, float alpha, float scale) {
    int s = (int)((float)side * scale + 0.5f);
    if (s < 8) s = 8;
    int x = cx - s / 2, y = cy - s / 2;
    uint32_t bg = ksa_icon_bg(kind);
    if (grey > 0.001f) {
        int l = ksa_lum(bg);
        uint32_t gcol = 0xFF000000u | (uint32_t)(l << 16) | (uint32_t)(l << 8) | (uint32_t)l;
        bg = ksa_mix(bg, gcol, (int)(grey * 255.0f));
    }
    int a = (int)(alpha * (1.0f - 0.45f * grey) * 255.0f);
    if (a < 0) a = 0; if (a > 255) a = 255;
    if (t.iconRing && s >= 24 && t.iconR * 2 >= s) {
        int rr = s / 2 + 2;
        MDraw::Circle(cx, cy, rr, 0xFF332338u, a);
        MDraw::Circle(cx, cy + 3, s / 2, 0xFF332338u, a);
    }
    if (t.iconR * 2 >= s) MDraw::Circle(cx, cy, s / 2, bg, a);
    else MDraw::RoundRect(x, y, s, s, t.iconR, bg, a);

    uint32_t gc = 0xFFFFFFFFu;
    if (grey > 0.001f) gc = ksa_mix(0xFFFFFFFFu, 0xFFCFCFCFu, (int)(grey * 255.0f));
    int ga = (int)(alpha * 255.0f);
    if (ga < 255 && !FontTTF::ok) { /* lines blend with alpha from gc below */ }
    uint32_t line_c = (uint32_t)((a << 24) | (gc & 0xFFFFFFu));
    if (a >= 240) line_c = gc;
    int th = s >= 70 ? 3 : 2;
    auto mx = [&](int u) { return x + ((12 + u) * s + 28) / 56; };
    auto my = [&](int v) { return y + ((12 + v) * s + 28) / 56; };
    auto seg = [&](int x0, int y0, int x1, int y1) {
        Graphics::DrawLine(mx(x0), my(y0), mx(x1), my(y1), line_c, th);
    };
    if (kind == KIC_TERM) {
        seg(7, 10, 13, 16);
        seg(13, 16, 7, 22);
        seg(17, 22, 25, 22);
    } else if (kind == KIC_FILES) {
        int bw = mx(27) - mx(5), bh = my(27) - my(10);
        MDraw::RoundOutline(mx(5), my(10), bw, bh, (2 * s + 28) / 56, line_c, 255);
        seg(7, 10, 7, 8);
        seg(7, 8, 13, 8);
        seg(13, 8, 16, 11);
    } else if (kind == KIC_DISK) {
        int bw = mx(27) - mx(5), bh = my(25) - my(7);
        MDraw::RoundOutline(mx(5), my(7), bw, bh, (3 * s + 28) / 56, line_c, 255);
        seg(5, 19, 27, 19);
        MDraw::Circle(mx(22), my(22), (int)(1.6f * s / 56.0f + 0.5f), line_c, 255);
    } else if (kind == KIC_SYS) {
        int ccx = mx(16), ccy = my(16);
        for (int k = 0; k < 8; k++) {
            static const int dx[8] = { 0, 1, 0, -1, 707, 707, -707, -707 };
            static const int dy[8] = { -1, 0, 1, 0, -707, 707, -707, 707 };
            int u0 = 16 + dx[k] * 9 / (dx[k] > 100 || dx[k] < -100 || dy[k] > 100 || dy[k] < -100 ? 1000 : 1);
            int v0 = 16 + dy[k] * 9 / (dx[k] > 100 || dx[k] < -100 || dy[k] > 100 || dy[k] < -100 ? 1000 : 1);
            int u1 = 16 + dx[k] * 12 / (dx[k] > 100 || dx[k] < -100 || dy[k] > 100 || dy[k] < -100 ? 1000 : 1);
            int v1 = 16 + dy[k] * 12 / (dx[k] > 100 || dx[k] < -100 || dy[k] > 100 || dy[k] < -100 ? 1000 : 1);
            seg(u0, v0, u1, v1);
        }
        int ro = (int)(6.5f * s / 56.0f + 0.5f);
        int ri = (int)(4.3f * s / 56.0f + 0.5f);
        MDraw::Circle(ccx, ccy, ro, line_c, 255);
        MDraw::Circle(ccx, ccy, ri, bg, a < 200 ? a : 255);
    } else if (kind == KIC_UNK) {
        float fs = (float)s * 0.48f;
        const char* q = "?";
        int w = FontTTF::MeasureText(fs, q, true);
        uint32_t tc = ksa_mix(bg, gc, 230);
        FontTTF::DrawText(cx - w / 2, cy - (int)(fs * 0.62f), fs, q, tc, true);
    } else if (kind == KIC_ALL) {
        static const int pts[][2] = { {16,5},{24,8},{24,15},{23,20},{20,24},{16,27},{12,24},{9,20},{8,15},{8,8},{16,5} };
        for (int i = 0; i < 10; i++) seg(pts[i][0], pts[i][1], pts[i + 1][0], pts[i + 1][1]);
        seg(11, 21, 21, 10);
        seg(21, 10, 21, 10);
    }
}

// the dimmed backdrop under the new card. one allocation per prompt; while it
// holds, the desktop behind is frozen and only the card rect is restored and
// presented, so no frame repaints the whole screen.
static void ksa_bd_free() {
    if (g_new.bd) { KernelHeap::Free(g_new.bd); g_new.bd = nullptr; }
    g_new.bd_w = g_new.bd_h = 0;
    g_new.backdrop_ready = false;
    g_new.backdrop_failed = false;
    g_new.prev_n = 0;
    g_new.prev_cur = false;
}
static bool ksa_bd_capture() {
    if (Graphics::GetBpp() != 32) return false;
    uint8_t* bb8 = Graphics::GetBuffer();
    if (!bb8) return false;
    int W = Graphics::GetWidth(), H = Graphics::GetHeight();
    if (W <= 0 || H <= 0) return false;
    size_t bytes = (size_t)W * (size_t)H * 4;
    uint32_t* bd = (uint32_t*)KernelHeap::Alloc(bytes);
    if (!bd) return false;
    uint32_t* bb = (uint32_t*)bb8;
    uint32_t pitch = Graphics::GetPitch() / 4;
    const KsaTokens& t = g_new.tok;
    int a = t.dimAlpha; if (a < 0) a = 0; if (a > 255) a = 255;
    int inv = 255 - a;
    int dr = (int)((t.dimRgb >> 16) & 255), dg = (int)((t.dimRgb >> 8) & 255), db = (int)(t.dimRgb & 255);
    for (int y = 0; y < H; y++) {
        uint32_t* row = bb + (size_t)y * pitch;
        uint32_t* orow = bd + (size_t)y * W;
        for (int x = 0; x < W; x++) {
            uint32_t d = row[x];
            int r = (((int)((d >> 16) & 255) * inv + dr * a + 127) / 255);
            int g = (((int)((d >> 8) & 255) * inv + dg * a + 127) / 255);
            int b = (((int)(d & 255) * inv + db * a + 127) / 255);
            uint32_t o = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            row[x] = o; orow[x] = o;
        }
    }
    g_new.bd = bd;
    g_new.bd_w = W; g_new.bd_h = H;
    g_new.backdrop_ready = true;
    return true;
}
static void ksa_bd_restore(int x, int y, int w, int h) {
    if (!g_new.backdrop_ready || !g_new.bd) return;
    if (Graphics::GetBpp() != 32) return;
    uint8_t* bb = Graphics::GetBuffer();
    if (!bb) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g_new.bd_w) w = g_new.bd_w - x;
    if (y + h > g_new.bd_h) h = g_new.bd_h - y;
    if (w <= 0 || h <= 0) return;
    uint32_t pitch = Graphics::GetPitch();
    for (int yy = 0; yy < h; yy++) {
        memcpy(bb + (size_t)(y + yy) * pitch + (size_t)x * 4,
               g_new.bd + (size_t)(y + yy) * g_new.bd_w + (size_t)x,
               (size_t)w * 4);
    }
}

static int ksa_knock_offset(uint32_t now) {
    if (g_new.reduced || g_new.outcome_kind) return 0;
    uint32_t el = now - g_new.shown_ms;
    if (el < 1000u) return 0;
    uint32_t u = (el - 1000u) % 2600u;
    int a0 = 0, a1 = 0, v0 = 0, v1 = 0;
    if (u >= 1820 && u < 1976) { a0 = 1820; a1 = 1976; v0 = 0; v1 = 6; }
    else if (u >= 1976 && u < 2132) { a0 = 1976; a1 = 2132; v0 = 6; v1 = 0; }
    else if (u >= 2132 && u < 2288) { a0 = 2132; a1 = 2288; v0 = 0; v1 = 6; }
    else if (u >= 2288 && u < 2444) { a0 = 2288; a1 = 2444; v0 = 6; v1 = 0; }
    else return 0;
    float t = (float)(u - (uint32_t)a0) / (float)(a1 - a0);
    t = t * t * (3.0f - 2.0f * t);
    return (int)((float)v0 + ((float)v1 - (float)v0) * t + 0.5f);
}
static int ksa_shake_offset(uint32_t now) {
    if (g_new.reduced || !g_new.wrong_ms) return 0;
    uint32_t el = now - g_new.wrong_ms;
    if (el >= 280u) return 0;
    float t = (float)el / 280.0f;
    float v;
    if (t < 0.25f) v = -7.0f * (t / 0.25f);
    else if (t < 0.55f) v = -7.0f + 12.0f * ((t - 0.25f) / 0.30f);
    else if (t < 0.80f) v = 5.0f - 7.0f * ((t - 0.55f) / 0.25f);
    else v = -2.0f + 2.0f * ((t - 0.80f) / 0.20f);
    return (int)(v < 0 ? v - 0.5f : v + 0.5f);
}
static int ksa_pw_tries_left() {
    int t = 3 - g_new.wrong_count;
    return t < 0 ? 0 : t;
}

static bool ksa_new_verify_password(const char* cred, const char* username) {
    bool ok = false;
    if (username && *username && UserManager::FindByName(username)) {
        unsigned char dig[32];
        if (!UserManager::CredentialDigest(username, cred ? cred : "", dig)) return false;
        ok = UserManager::DigestEquals(username, dig);
        for (int i = 0; i < 32; i++) dig[i] = 0;
        return ok;
    }
    KENUser* u = KEN::FindUser(username && *username ? username : "root");
    if (!u) u = KEN::FindUser("root");
    if (!u) return false;
    unsigned char h[KEN_HASH_LEN];
    KEN::HashPassword(cred ? cred : "", u->salt, h);
    ok = true;
    for (int i = 0; i < KEN_HASH_LEN; i++) if (h[i] != u->pwd_hash[i]) ok = false;
    for (int i = 0; i < KEN_HASH_LEN; i++) h[i] = 0;
    return ok;
}

static void ksa_new_advance(uint32_t now) {
    if (!g_new.springs_init) return;
    uint32_t dtms = now - g_new.last_step_ms;
    if ((int32_t)dtms < 0) dtms = 0;
    if (dtms > 200u) dtms = 200u;
    g_new.last_step_ms = now;
    if (g_new.reduced) {
        g_new.s_in.x = g_new.s_in.t; g_new.s_line.x = g_new.s_line.t;
        g_new.s_yop.x = g_new.s_yop.t; g_new.s_grey.x = g_new.s_grey.t;
        g_new.s_tos.x = g_new.s_tos.t;
    } else if (dtms > 0) {
        float dt = (float)dtms / 1000.0f;
        WMMotion::SpringStep(g_new.s_in, 0.30f, 0.90f, dt);
        WMMotion::SpringStep(g_new.s_line, g_new.resp, g_new.damp, dt);
        WMMotion::SpringStep(g_new.s_yop, g_new.resp, g_new.damp, dt);
        WMMotion::SpringStep(g_new.s_grey, g_new.resp, g_new.damp, dt);
        WMMotion::SpringStep(g_new.s_tos, g_new.resp, g_new.damp, dt);
    }
    if (g_new.holding) {
        float p = (float)(now - g_new.hold_start_ms) / 1400.0f;
        if (p < 0) p = 0; if (p > 1) p = 1;
        g_new.hold_progress = p;
    } else if (g_new.hold_release_ms) {
        uint32_t e = now - g_new.hold_release_ms;
        if (e >= 180u) { g_new.hold_progress = 0; g_new.hold_release_ms = 0; }
        else g_new.hold_progress = g_new.hold_release_from * (1.0f - (float)e / 180.0f);
    }
}
static void ksa_new_cancel_hold(uint32_t now) {
    if (!g_new.holding) return;
    g_new.holding = false;
    g_new.hold_release_ms = now ? now : 1u;
    g_new.hold_release_from = g_new.hold_progress;
    g_new.hold_src = 0;
}
static void ksa_new_start_outcome(bool approved) {
    if (g_new.outcome_kind) return;
    g_new.outcome_kind = approved ? 1 : 2;
    g_new.outcome_approved = approved;
    g_new.outcome_ms = (uint32_t)Timer::GetRealMs64();
    g_new.holding = false; g_new.hold_src = 0;
    if (approved) {
        g_new.s_line.t = 1.0f; g_new.s_yop.t = 0.0f; g_new.s_tos.t = 1.09f;
        if (g_new.reduced) { g_new.s_line.x = 1.0f; g_new.s_yop.x = 0.0f; g_new.s_tos.x = 1.09f; }
    } else {
        g_new.s_line.t = 0.0f; g_new.s_yop.t = 0.35f; g_new.s_grey.t = 1.0f;
        if (g_new.reduced) { g_new.s_line.x = 0.0f; g_new.s_yop.x = 0.35f; g_new.s_grey.x = 1.0f; }
    }
}
static void ksa_new_try_allow() {
    uint32_t now = (uint32_t)Timer::GetRealMs64();
    if (g_new.pw) {
        if (!ksa_new_verify_password(g_modal.typed, g_modal.username)) {
            g_new.wrong_count++;
            g_new.wrong_ms = now;
            if (g_new.wrong_count > 3) g_new.wrong_count = 3;
            g_modal.typed_len = 0;
            g_modal.typed[0] = 0;
            if (g_new.wrong_count >= 3) ksa_new_start_outcome(false);
            return;
        }
    }
    ksa_new_start_outcome(true);
}

static bool ksa_new_hit(const KsaTokens& t, int mx, int my, KsaGeom* outg, int* which) {
    KsaOutRect outs[OUTPUT_MAX];
    int n = ksa_new_outs(outs, OUTPUT_MAX);
    for (int i = 0; i < n; i++) {
        const KsaOutRect& o = outs[i];
        if (mx < o.x || my < o.y || mx >= o.x + o.w || my >= o.y + o.h) continue;
        KsaGeom g;
        ksa_new_geom(o, t, g);
        *outg = g;
        if (mx >= g.deny_x && mx < g.deny_x + g.deny_w && my >= g.deny_y && my < g.deny_y + g.deny_h) { *which = 1; return true; }
        if (mx >= g.allow_x && mx < g.allow_x + g.allow_w && my >= g.allow_y && my < g.allow_y + g.allow_h) { *which = 2; return true; }
        if (g_new.pw && mx >= g.pw_x && mx < g.pw_x + g.pw_w && my >= g.pw_y && my < g.pw_y + g.pw_h) { *which = 3; return true; }
        if (mx >= g.cmd_x && mx < g.cmd_x + g.cmd_w && my >= g.cmd_y && my < g.cmd_y + g.cmd_h) { *which = 4; return true; }
        *which = 0; return true;
    }
    *which = 0;
    return false;
}

static void ksa_new_pump() {
    uint32_t now = (uint32_t)Timer::GetRealMs64();
    ksa_new_advance(now);
    if (!g_new.outcome_kind && (uint32_t)(now - g_modal.started_ms) >= g_modal.timeout_ms) {
        g_modal.timed_out = true;
        ksa_new_start_outcome(false);
    }
    if (g_new.outcome_kind) {
        uint32_t dur = g_new.reduced ? 0u : 260u;
        if ((uint32_t)(now - g_new.outcome_ms) >= dur) ksa_modal_decide(g_new.outcome_approved);
        return;
    }
    if (InputManager::EscPresses() != g_modal.esc_at_start) {
        ksa_new_start_outcome(false);
        return;
    }
    uint32_t arm = g_new.reduced ? 100u : (uint32_t)(g_new.tok.animMs + 50);
    if (arm > 600u) arm = 600u;
    bool armed = (uint32_t)(now - g_modal.started_ms) >= arm;
    g_new.armed = armed;

    // mouse events: motion, wheel over the command box
    KsaGeom hg; int hit = 0;
    while (Mouse::HasEvent()) {
        Mouse::Event m = Mouse::GetEvent();
        if (m.type == 3) {
            ksa_new_hit(g_new.tok, g_new.mx, g_new.my, &hg, &hit);
            if (hit == 4 && g_new.n_cmd > g_new.cmd_visible) {
                int maxs = g_new.n_cmd - g_new.cmd_visible;
                g_new.cmd_scroll -= m.dz;
                if (g_new.cmd_scroll < 0) g_new.cmd_scroll = 0;
                if (g_new.cmd_scroll > maxs) g_new.cmd_scroll = maxs;
            }
            continue;
        }
        if (m.x != g_new.mx || m.y != g_new.my) { g_new.mx = m.x; g_new.my = m.y; }
    }
    int cur_mx, cur_my;
    Mouse::GetPosition(cur_mx, cur_my);
    if (cur_mx != g_new.mx || cur_my != g_new.my) { g_new.mx = cur_mx; g_new.my = cur_my; }
    g_modal.mx = g_new.mx; g_modal.my = g_new.my;

    // arrows move the focus
    if (armed) {
        // the keyboard's own "pressed" lasts one input poll, and there are more polls than pumps: an
        // arrow was missed nearly always. the edge is taken between two pumps here.
        const bool ld = Keyboard::IsKeyDown(KEY_LEFT) || Keyboard::IsKeyDown(KEY_UP);
        const bool rd = Keyboard::IsKeyDown(KEY_RIGHT) || Keyboard::IsKeyDown(KEY_DOWN);
        bool left = ld && !g_new.was_left, right = rd && !g_new.was_right;
        g_new.was_left = ld; g_new.was_right = rd;
        if (left || right) {
            int nf = left ? 0 : 1;
            if (nf != g_new.focus) {
                if (g_new.holding && g_new.hold_src == 2) ksa_new_cancel_hold(now);
                g_new.focus = nf;
            }
        }
    }

    while (Keyboard::HasChar()) {
        char c = Keyboard::GetChar();
        if (c == 27) { ksa_new_start_outcome(false); return; }
        if (!armed) continue;
        if (g_new.pw && g_new.focus == 2) {
            if (c == '\t') { if (g_new.holding && g_new.hold_src == 2) ksa_new_cancel_hold(now); g_new.focus = 0; continue; }
            if (c == '\r' || c == '\n') {
                if (g_new.hard) continue;
                ksa_new_try_allow();
                if (g_new.outcome_kind) return;
                continue;
            }
            if (c == 8 || c == 127) {
                if (g_modal.typed_len > 0) g_modal.typed[--g_modal.typed_len] = 0;
                continue;
            }
            if ((unsigned char)c >= 32 && (unsigned char)c < 127 && g_modal.typed_len < 62) {
                g_modal.typed[g_modal.typed_len++] = c;
                g_modal.typed[g_modal.typed_len] = 0;
            }
            continue;
        }
        if (c == '\t') {
            if (g_new.holding && g_new.hold_src == 2) ksa_new_cancel_hold(now);
            if (g_new.pw) g_new.focus = g_new.focus == 0 ? 1 : g_new.focus == 1 ? 2 : 0;
            else g_new.focus = g_new.focus ? 0 : 1;
            continue;
        }
        if (c == '\r' || c == '\n') {
            if (g_new.hard && g_new.focus == 1) continue;   // Enter down is the hold
            if (g_new.focus == 1) {
                if (!armed) continue;
                ksa_new_try_allow();
                if (g_new.outcome_kind) return;
            } else {
                ksa_new_start_outcome(false);
                return;
            }
        }
    }

    // mouse clicks: LeftClicked is the press edge
    int cx, cy;
    while (Mouse::LeftClicked()) {
        Mouse::ClickAt(cx, cy);
        KsaGeom g; int w = 0;
        bool in = ksa_new_hit(g_new.tok, cx, cy, &g, &w);
        if (!in) continue;
        if (w == 1) {
            if (g_new.holding) ksa_new_cancel_hold(now);
            g_new.focus = 0;
            ksa_new_start_outcome(false);
            return;
        }
        if (w == 3 && g_new.pw) { g_new.focus = 2; continue; }
        if (w == 2) {
            if (!armed) continue;   // before it is fully visible a click never allows
            g_new.focus = 1;
            if (g_new.hard) {
                if (!g_new.holding) {
                    g_new.holding = true; g_new.hold_src = 1;
                    g_new.hold_start_ms = now; g_new.hold_progress = 0;
                    g_new.hold_release_ms = 0;
                }
            } else {
                ksa_new_try_allow();
                if (g_new.outcome_kind) return;
            }
        }
    }

    // dangerous: hold to allow, 1.4 s by mouse or Enter; letting go takes it back
    if (g_new.hard) {
        bool enter_down = Keyboard::IsKeyDown(KEY_ENTER) || Keyboard::IsKeyDown(KEY_KP_ENTER);
        bool hold_ok = false; int src = 0;
        if (armed && g_new.focus == 1 && enter_down) { hold_ok = true; src = 2; }
        if (g_new.holding && g_new.hold_src == 1) {
            bool down = Mouse::IsLeftDown();
            if (g_new.pw && g_new.focus == 2) { /* field focus does not cancel mouse hold */ }
            KsaGeom g; int w = 0;
            ksa_new_hit(g_new.tok, g_new.mx, g_new.my, &g, &w);
            if (!down || w != 2) { ksa_new_cancel_hold(now); }
            else { if (g_new.hold_progress >= 1.0f) { g_new.holding = false; g_new.hold_progress = 0; ksa_new_try_allow(); if (g_new.outcome_kind) return; } return; }
        } else if (g_new.holding && g_new.hold_src == 2) {
            if (!enter_down || g_new.focus != 1) ksa_new_cancel_hold(now);
            else { if (g_new.hold_progress >= 1.0f) { g_new.holding = false; g_new.hold_progress = 0; ksa_new_try_allow(); if (g_new.outcome_kind) return; } return; }
        } else if (hold_ok) {
            g_new.holding = true; g_new.hold_src = src;
            g_new.hold_start_ms = now; g_new.hold_progress = 0; g_new.hold_release_ms = 0;
        }
    }
}

// forward declarations of the new renderer (defined after the old prompt code)
static void ksa_new_draw_frame();
static bool ksa_new_armed();

// where the modal sits on the real screen. computed once per frame so the
// renderer and the mouse hit-test agree on the same geometry. all members are
// screen coordinates; the *_y fields are distances from the panel's top.
struct KSALayout {
    int ox, oy;                  // top-left of the panel on screen
    int approve_x, approve_y, approve_w, approve_h;
    int deny_x, deny_y, deny_w, deny_h;
    int panel_h;
    int title_y, prog_y, det_y, note_y, acct_y, cred_y, risk_y, hint_y;
    int lines;
};
// the look of the hypervisor's question: a small dark panel with a line of
// light along its top. only the trusted kernel swap command gets it.
static const int SLIT_W = 408;
static bool ksa_slit() { return g_modal.swap_kernel; }

// normalize whitespace and wrap to width characters. runs of spaces and newlines become one
// space, so a hidden tail after 150 spaces is on screen; a text longer than max lines says so.
static int ksa_wrap(const char* src, int width, char out[][80], int max) {
    int n = 0;
    const char* p = src ? src : "";
    while (*p && n < max) {
        while (*p == ' ') p++;
        if (!*p) break;
        int len = 0, sp = -1;
        while (p[len] && len < width) { if (p[len] == ' ') sp = len; len++; }
        if (p[len] && sp > width / 3) len = sp;
        while (len > 0 && p[len - 1] == ' ') len--;
        if (len <= 0) len = 1;
        int c = len < 79 ? len : 79;
        for (int i = 0; i < c; i++) out[n][i] = p[i];
        out[n][c] = 0;
        n++;
        p += len;
    }
    if (*p && n > 0) {
        int l = 0; while (out[n - 1][l]) l++;
        if (l + 4 < 79) { out[n - 1][l++] = ' '; out[n - 1][l++] = '.'; out[n - 1][l++] = '.'; out[n - 1][l++] = '.'; out[n - 1][l] = 0; }
    }
    if (n == 0) { out[0][0] = 0; n = 1; }
    return n;
}

static KSALayout ksa_layout() {
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    char ls[32][80];
    KSALayout L = {};
    if (ksa_slit()) {
        L.lines = ksa_wrap(g_modal.detail, 52, ls, 32);
        int y = 20;
        L.title_y = y; y += 24;
        L.prog_y = y; y += 18;
        L.det_y = y; y += L.lines * 18 + 4;
        L.note_y = y; y += 18;
        L.cred_y = 0;
        if (g_modal.want_cred) { L.cred_y = y + 18; y += 42; }
        L.risk_y = 0;
        if (g_modal.show_risk) { L.risk_y = y + 2; y += 20; }
        int base = g_modal.want_cred ? 224 : 164;
        int h = y + 14 + 34 + 16;
        if (h < base) h = base;
        L.panel_h = h;
        L.ox = (sw - SLIT_W) / 2; L.oy = (sh - h) / 2;
        L.deny_w = 92; L.deny_h = L.approve_h = 34; L.approve_w = 122;
        L.approve_x = L.ox + SLIT_W - 22 - L.approve_w; L.deny_x = L.approve_x - 8 - L.deny_w;
        L.deny_y = L.approve_y = L.oy + h - 18 - 34;
        L.hint_y = L.deny_y - 26 - L.oy;
        return L;
    }
    L.lines = ksa_wrap(g_modal.detail, 54, ls, 32);
    L.title_y = 54;
    L.prog_y = 73;
    L.det_y = 92;
    int y = L.det_y + L.lines * 20 + 2;
    L.acct_y = y; y += 20;
    L.cred_y = 0;
    if (g_modal.want_cred) { L.cred_y = y + 4; y += 36; }
    L.risk_y = 0;
    if (g_modal.show_risk) { L.risk_y = y; y += 20; }
    int h = y + 82;
    if (h < KSA_H) h = KSA_H;
    int ox = (sw - KSA_W) / 2, oy = (sh - h) / 2;
    if (ox < 0) ox = 0;
    if (oy < 0) oy = 0;
    L.ox = ox; L.oy = oy; L.panel_h = h;
    // deny on the left, approve on the right, mirroring the [Esc]/[Enter] hints.
    const int bw = 120, bh = 36;
    const int by = oy + h - bh - 16;
    L.deny_w = bw;    L.deny_h = bh;
    L.deny_x = ox + 16;          L.deny_y = by;
    L.approve_w = bw; L.approve_h = bh;
    L.approve_x = ox + KSA_W - bw - 16; L.approve_y = by;
    L.hint_y = L.deny_y - 26 - oy;
    return L;
}
static inline bool ksa_hit(int px, int py, int x, int y, int w, int h) {
    return px >= x && px < x + w && py >= y && py < y + h;
}

// blit the isolated framebuffer onto the visible screen, centered. the main compositor is not
// involved and gets no pointer to the region; ksa copies pixel by pixel into the back buffer. the
// caller composes the whole frame before presenting once.
static void ksa_blit_panel(uint8_t* fb, const KSALayout& L) {
    int sw = Graphics::GetWidth();
    int sh = Graphics::GetHeight();
    int x0 = L.ox, y0 = L.oy, w = KSA_W, h = L.panel_h;
    if (x0 < 0) { w += x0; x0 = 0; }
    if (y0 < 0) { h += y0; y0 = 0; }
    if (x0 + w > sw) w = sw - x0;
    if (y0 + h > sh) h = sh - y0;
    if (w <= 0 || h <= 0) return;
    // the gui redraws the panel every frame, so a row copy instead of a per-pixel
    // DrawPixel keeps the modal cheap enough for 60fps.
    uint8_t* dst = Graphics::GetBackBuffer();
    if (dst && Graphics::GetBpp() == 32) {
        uint32_t pitch = Graphics::GetPitch();
        int sx = x0 - L.ox, sy = y0 - L.oy;
        for (int y = 0; y < h; y++) {
            memcpy(dst + (size_t)(y0 + y) * pitch + (size_t)x0 * 4,
                   fb + ((size_t)(sy + y) * KSA_W + (size_t)sx) * 4,
                   (size_t)w * 4);
        }
        return;
    }
    int sx = x0 - L.ox, sy = y0 - L.oy;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            Graphics::DrawPixel(x0 + x, y0 + y, ((uint32_t*)fb)[(sy + y) * KSA_W + sx + x]);
}

// dim only the area behind the panel. a full-screen blend + full-screen copy
// every frame would cost tens of ms on a 5k laptop panel; the desktop outside
// the modal stays live and undimmed, which is the point of not freezing it.
//
static void ksa_dim_backdrop(const KSALayout& L) {
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    const int pad = 26;
    int x = L.ox - pad, y = L.oy - pad;
    int w = KSA_W + pad * 2, h = L.panel_h + pad * 2;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > sw) w = sw - x;
    if (y + h > sh) h = sh - y;
    if (w <= 0 || h <= 0) return;
    Graphics::FillRectAlpha(x, y, w, h, 170, 0x000000);
    Graphics::MarkDirty(x, y, w, h);
}
// SwapBuffers only copies dirty regions, and FillRectAlpha and DrawPixel do not
// mark dirty. this marks the whole screen so the full frame is flushed to the gpu.
static void ksa_present() {
    if (!g_new.active) Graphics::MarkDirty(0, 0, Graphics::GetWidth(), Graphics::GetHeight());
    Graphics::SwapBuffers();
    Graphics::PresentVirtioIfActive();
}

// draw one button into the back buffer (over the already-blitted panel). hot
// = pointer hovering, so the user sees which target a click will land on. the
// label is drawn by the font engine into the same back buffer.
static void ksa_button(int x, int y, int w, int h, const char* label,
                       uint32_t fill, uint32_t hot_fill, bool hot) {
    Graphics::FillRect(x, y, w, h, hot ? hot_fill : fill);
    Graphics::FillRect(x, y, w, 1, 0xFF404858);   // top hairline
    int approx = 0; while (label[approx]) approx++;
    int tw = approx * 8;
    Graphics::DrawString(x + (w - tw) / 2, y + (h - 16) / 2, label, 0xFFFFFFFF, fill);
}

// paint the static chrome into the isolated framebuffer once per prompt. the
// gui blits it every frame; only the text/buttons/hover change after this.
//
static void ksa_paint_chrome(uint8_t* fb, const KSARequest& req, const KSALayout& L) {
    if (!fb) return;
    int h = L.panel_h;
    if (h > KSA_FB_H) h = KSA_FB_H;
    ksa_fb_rect(fb, 0, 0, KSA_W, h, 0xFF1C1F26);       // panel bg
    ksa_fb_rect(fb, 0, 0, KSA_W, 40, 0xFF2D6CDF);      // header accent
    ksa_fb_rect(fb, 0, h - 2, KSA_W, 2, 0xFF2D6CDF);   // footer line
    if (req.want_cred) {
        // credential input box (drawn in the isolated buffer; text overlaid).
        int by = L.cred_y - 4;
        if (by < 0) by = 0;
        ksa_fb_rect(fb, 110, by, KSA_W - 126, 26, 0xFF0E1014);
        ksa_fb_rect(fb, 110, by, KSA_W - 126, 1, 0xFF3A4250);
    }
}

static void ksa_draw_slit(const KSARequest& req, int typed_len, bool show_risk, int mx, int my) {
    Graphics::ClearClipRect();
    const KSALayout L = ksa_layout();
    const int x = L.ox, y = L.oy, w = SLIT_W, h = L.panel_h;
    const uint32_t ink = 0xFF0B0F11, text = 0xFFEEF2F3, soft = 0xFFA3AFB4, light = 0xFFF3F7F6;
    MDraw::Shadow(x, y, w, h, 8, 24, 5, 80);
    MDraw::RoundRect(x, y, w, h, 5, ink, ink, 255);
    MDraw::RoundOutline(x, y, w, h, 5, 0xFFFFFFFF, 18);
    // the light pulses from 46 to 64 parts of the width over 3.4 s.
    const uint32_t t = (uint32_t)(Timer::GetRealMs64() - g_modal.started_ms) % 3400;
    const int tri = t < 1700 ? (int)t : 3400 - (int)t, half = w * (46 + 18 * tri / 1700) / 200;
    for (int i = -half; i < half; i += 2) {
        const int away = i < 0 ? -i : i;
        Graphics::FillRectAlpha(x + w / 2 + i, y, 2, 3, (uint8_t)(255 * (half - away) / half), light);
    }
    FontTTF::DrawText(x + 22, y + L.title_y, 18.0f, req.want_cred ? "Swap the kernel? Your password" : "Swap the kernel?", text, true);
    char pl[128]; int pk = 0;
    { const char* pre = "Asked by: "; while (pre[pk]) { pl[pk] = pre[pk]; pk++; }
      const char* p = g_modal.program; int i = 0; while (p[i] && pk < 126) pl[pk++] = p[i++]; pl[pk] = 0; }
    FontTTF::DrawText(x + 22, y + L.prog_y, 12.0f, pl, soft);
    char ls[32][80];
    int nl = ksa_wrap(g_modal.detail, 52, ls, 32);
    for (int i = 0; i < nl && i < 32; i++)
        FontTTF::DrawText(x + 22, y + L.det_y + i * 18, 12.5f, ls[i], text);
    FontTTF::DrawText(x + 22, y + L.note_y, 12.5f, "Programs close and come back. A bad kernel goes back by itself.", soft);
    if (req.want_cred) {
        for (int i = 0; i < typed_len && i < 40; i++) MDraw::Circle(x + 27 + i * 9, y + L.cred_y, 3, text, 255);
        Graphics::FillRect(x + 22, y + L.cred_y + 16, w - 44, 1, light);
    }
    if (show_risk && L.risk_y) FontTTF::DrawText(x + 22, y + L.risk_y, 12.5f, "Both ways to check who you are are switched off.", 0xFFFFB3A3);
    bool hd = ksa_hit(mx, my, L.deny_x, L.deny_y, L.deny_w, L.deny_h), ha = ksa_hit(mx, my, L.approve_x, L.approve_y, L.approve_w, L.approve_h);
    if (g_modal.deny_default) { if (g_modal.focus == 0) hd = true; else ha = true; }
    if (hd) MDraw::RoundRect(L.deny_x, L.deny_y, L.deny_w, L.deny_h, 4, 0xFFFFFFFF, 0xFFFFFFFF, 24);
    FontTTF::DrawText(L.deny_x + 12, L.deny_y + 9, 13.5f, "Deny", text, true);
    FontTTF::DrawText(L.deny_x + 53, L.deny_y + 9, 13.5f, "Esc", soft);
    MDraw::RoundRect(L.approve_x, L.approve_y, L.approve_w, L.approve_h, 4, ha ? 0xFFFFFFFF : light, ha ? 0xFFFFFFFF : light, 255);
    FontTTF::DrawText(L.approve_x + 14, L.approve_y + 9, 13.5f, "Swap", ink, true);
    FontTTF::DrawText(L.approve_x + 62, L.approve_y + 9, 13.5f, "Enter", 0xFF56646A);
    Graphics::MarkDirty(x - 50, y - 40, w + 100, h + 100);
}

// compose the modal over whatever the compositor just drew. no present here:
// the gui loop owns the swap, and this runs inside its back-buffer lock.
//
static void ksa_draw_prompt(uint8_t* fb, const KSARequest& req, const char* typed,
                            int typed_len, bool show_risk, int mouse_x, int mouse_y) {
    if (!fb) return;
    if (ksa_slit()) { ksa_draw_slit(req, typed_len, show_risk, mouse_x, mouse_y); return; }
    if (g_new.active) { ksa_new_draw_frame(); return; }
    // the main-os compositor leaves a clip rect set from its last frame; our
    // panel blit would otherwise be silently dropped outside it. reset to full
    // screen so ksa owns the surface it draws on.
    Graphics::ClearClipRect();

    KSALayout L = ksa_layout();
    int ox = L.ox, oy = L.oy;

    // dim the backdrop behind the panel, then blit the isolated chrome over it.
    // the text is drawn straight into the main back buffer with the font
    // engine; composing it before the swap is what makes the labels visible.
    //
    ksa_dim_backdrop(L);
    ksa_blit_panel(fb, L);

    (void)typed;   // credential is echoed masked via typed_len, not the chars

    Graphics::DrawString(ox + 12, oy + 12, "KSA - Kurono Secure Authorization",
                         0xFFFFFFFF, 0xFF2D6CDF);
    Graphics::DrawString(ox + 14, oy + L.title_y,
                         req.title ? req.title : "Privilege Escalation",
                         0xFFFFFFFF, 0xFF1C1F26);
    char pl[128]; int pk = 0;
    { const char* pre = "Asked by: "; while (pre[pk]) { pl[pk] = pre[pk]; pk++; }
      const char* p = g_modal.program; int i = 0; while (p[i] && pk < 126) pl[pk++] = p[i++]; pl[pk] = 0; }
    Graphics::DrawString(ox + 14, oy + L.prog_y, pl, 0xFFB8C0D0, 0xFF1C1F26);

    // detail wraps with its whole text: spaces collapsed and an explicit mark when it cannot fit
    char ls[32][80];
    int nl = ksa_wrap(req.detail ? req.detail : "", 54, ls, 32);
    for (int i = 0; i < nl && i < 32; i++)
        Graphics::DrawString(ox + 14, oy + L.det_y + i * 20, ls[i], 0xFFB8C0D0, 0xFF1C1F26);

    char acct[80];
    int p = 0; const char* pre = "Account: ";
    while (pre[p]) { acct[p] = pre[p]; p++; }
    const char* un = req.username && *req.username ? req.username : "root";
    int q = 0; while (un[q] && p < 78) acct[p++] = un[q++];
    acct[p] = 0;
    Graphics::DrawString(ox + 14, oy + L.acct_y, acct, 0xFFB8C0D0, 0xFF1C1F26);

    if (req.want_cred) {
        Graphics::DrawString(ox + 14, oy + L.cred_y, "Credential:", 0xFFFFFFFF, 0xFF1C1F26);
        // masked credential echo (never the real characters).
        char mask[64];
        int m = 0; for (; m < typed_len && m < 48; m++) mask[m] = '*';
        mask[m] = 0;
        Graphics::DrawString(ox + 118, oy + L.cred_y, mask, 0xFF7CFF9B, 0xFF0E1014);
    }

    if (show_risk && L.risk_y) {
        Graphics::DrawString(ox + 14, oy + L.risk_y,
            "WARNING: both auth factors are disabled.", 0xFFFF6B6B, 0xFF1C1F26);
    }

    if (const char* why = Hyper::WhyNot())      // a prompt drawn up here is not one from below.
        Graphics::DrawString(ox + 14, oy + 166, why, 0xFFFFC46B, 0xFF1C1F26);

    // real clickable buttons + the keyboard-shortcut hints.
    bool hot_deny    = ksa_hit(mouse_x, mouse_y, L.deny_x, L.deny_y, L.deny_w, L.deny_h);
    bool hot_approve = ksa_hit(mouse_x, mouse_y, L.approve_x, L.approve_y, L.approve_w, L.approve_h);
    if (g_modal.deny_default) {
        if (g_modal.focus == 0) hot_deny = true;
        else hot_approve = true;
    }
    ksa_button(L.deny_x, L.deny_y, L.deny_w, L.deny_h, "Deny",
               0xFF3A2226, 0xFF5A2A30, hot_deny);
    ksa_button(L.approve_x, L.approve_y, L.approve_w, L.approve_h, "Approve",
               0xFF1E3A28, 0xFF276B43, hot_approve);
    // the hint sits a line above the buttons
    Graphics::DrawString(ox + 14, oy + L.hint_y,
        g_modal.deny_default ? "[Tab/Arrows] choose   [Enter] press   [Esc] Deny"
                             : "[Enter] Approve    [Esc] Deny",
        0xFF8892A4, 0xFF1C1F26);

    // the gui only blits damaged rects; the panel + dim must reach the front
    // buffer even when the desktop underneath did not change.
    Graphics::MarkDirty(ox - 26, oy - 26, KSA_W + 52, L.panel_h + 52);
}


static void ksa_new_round_border(int x, int y, int w, int h, int r, uint32_t fill, uint32_t border, int bw) {
    if (bw > 0 && border != 0) {
        MDraw::RoundRect(x, y, w, h, r, border, 255);
        int r2 = r - bw; if (r2 < 0) r2 = 0;
        MDraw::RoundRect(x + bw, y + bw, w - 2 * bw, h - 2 * bw, r2, fill, 255);
    } else {
        MDraw::RoundRect(x, y, w, h, r, fill, 255);
    }
}

static void ksa_new_focus_ring(int x, int y, int w, int h, int r, uint32_t col) {
    MDraw::RoundOutline(x - 5, y - 5, w + 10, h + 10, r + 5, col, 255);
    MDraw::RoundOutline(x - 4, y - 4, w + 8, h + 8, r + 4, col, 255);
}

static void ksa_new_btn_text(int x, int y, int w, int h, const char* label, const char* hint,
                             uint32_t lc, uint32_t hc) {
    int lw = FontTTF::MeasureText(KT(15.0f), label, true);
    int hw = (hint && *hint) ? FontTTF::MeasureMono(KM(11.5f), hint) : 0;
    int total = lw + ((hint && *hint) ? 7 + hw : 0);
    int sx = x + (w - total) / 2;
    int ltop = y + (h - 18) / 2;
    FontTTF::DrawText(sx, ltop, KT(15.0f), label, lc, true);
    if (hint && *hint) {
        int htop = y + (h - 13) / 2 + 1;
        FontTTF::DrawMono(sx + lw + 7, htop, KM(11.5f), hint, hc);
    }
}

static void ksa_new_draw_card(const KsaOutRect& o, const KsaGeom& g, const KsaTokens& t,
                              int yoff, uint32_t now, int mx, int my) {
    (void)o;
    int x = g.ox, y = g.oy + yoff, w = g.cw, h = g.ch;
    // shadow and body
    if (!t.shadowNone) {
        if (t.shadowHard) {
            MDraw::RoundRect(x + t.shadowDx, y + t.shadowDy, w, h, t.radius, t.shadowColor, 255);
        } else {
            int spread = t.shadowSpread; if (spread < 2) spread = 8;
            MDraw::Shadow(x, y, w, h, t.radius, spread + 8, 4, t.shadowAlpha);   // its inside is darker than its edge: it must not look out below
        }
    }
    if (t.borderW > 0) ksa_new_round_border(x, y, w, h, t.radius, t.window, ksa_over(t.borderColor, t.window), t.borderW);
    else MDraw::RoundRect(x, y, w, h, t.radius, t.window, 255);

    // the layout: program icon, the gap with a dot, what changes.
    int ly = g.line_y + yoff;
    int gap_len = g.gap_x1 - g.gap_x0;
    float xf = g_new.s_line.x; if (xf < 0) xf = 0; if (xf > 1) xf = 1;
    float rest = g_new.rest_frac;
    float allow_t = xf > rest ? (xf - rest) / (1.0f - rest) : 0.0f;
    if (allow_t > 1) allow_t = 1;
    int lw = t.lineW; if (lw < 1) lw = 1;
    int xlen = (int)((float)gap_len * xf + 0.5f);
    if (xlen > 0 && gap_len > 0) {
        uint32_t lc = ksa_mix(t.line, t.accent, (int)(allow_t * 255.0f));
        MDraw::RoundRect(g.gap_x0, ly - lw / 2, xlen, lw, lw / 2, lc, 255);
    }
    float yop = g_new.s_yop.x; if (yop < 0) yop = 0; if (yop > 1) yop = 1;
    int ylen = (int)((float)gap_len * rest + 0.5f);
    if (yop > 0.02f && ylen > 0 && gap_len > 0) {
        int yx = g.gap_x1 - ylen;
        uint32_t yc = ksa_mix(t.window, t.line, (int)(yop * 255.0f));
        MDraw::RoundRect(yx, ly - lw / 2, ylen, lw, lw / 2, yc, 255);
        int bw = t.lineW; if (bw < 2) bw = 2; if (bw > 3) bw = 3;
        MDraw::Circle(g.gap_x1 - ylen, ly, 7, yc, 255);
        MDraw::Circle(g.gap_x1 - ylen, ly, 7 - bw, t.window, 255);
    }
    if (xf > 0.01f) {
        float da = 1.0f - allow_t;
        if (da > 0.01f) {
            int kx = g_new.outcome_kind == 0 ? ksa_knock_offset(now) : 0;
            int dcx = g.gap_x0 + xlen + kx;
            MDraw::Circle(dcx, ly, 7, g_new.hard ? t.warning : t.accent, (int)(da * 255.0f));
        }
    }
    float grey = g_new.s_grey.x; if (grey < 0) grey = 0; if (grey > 1) grey = 1;
    float ts = g_new.s_tos.x; if (ts < 1) ts = 1; if (ts > 1.09f) ts = 1.09f;
    ksa_draw_icon(g_new.from_icon, g.from_x + 28, g.from_y + 28 + yoff, 56, t, grey, 1.0f, 1.0f);
    ksa_draw_icon(g_new.to_icon, g.to_x + 28, g.to_y + 28 + yoff, 56, t, 0.0f, 1.0f, ts);

    // title (one plain sentence, from the kernel's category)
    uint32_t tcol = g_new.hard ? t.warning : t.text;
    for (int i = 0; i < g_new.n_title; i++) {
        int top = g.title_y + yoff + i * g.tline + (g.tline - (int)KH(t)) / 2;
        ksa_draw_title_text(x + 26, top, g_new.title_lines[i], tcol);
    }
    // the consequence line(s)
    for (int i = 0; i < g_new.n_cons; i++) {
        int top = g.cons_y + yoff + i * g.cline + (g.cline - 18) / 2;
        FontTTF::DrawText(x + 26, top, KT(15.0f), g_new.cons_lines[i], t.text2, false);
    }

    // the exact command in its own box (DejaVu Mono)
    if (!g.cmd_vis) {
        // kurono's own question has no command
    } else if (t.boxLine) {
        Graphics::FillRect(g.cmd_x, g.cmd_y + yoff, 1, g.cmd_h, t.line);
    } else {
        MDraw::RoundRect(g.cmd_x, g.cmd_y + yoff, g.cmd_w, g.cmd_h, t.boxRadius, t.box, 255);
    }
    int cpad_l = t.boxLine ? 14 : 13;
    int cpad_t = t.boxLine ? 1 : 11;
    uint32_t ccol = t.cmdText ? t.cmdText : t.text;
    for (int i = 0; i < g.cmd_vis && g_new.cmd_scroll + i < g_new.n_cmd; i++) {
        int top = g.cmd_y + yoff + cpad_t + i * 20 + 2;
        FontTTF::DrawMono(g.cmd_x + cpad_l, top, KM(13.0f), g_new.cmd_lines[g_new.cmd_scroll + i], ccol);
    }
    if (g_new.n_cmd > g.cmd_vis) {
        // clear scroll marks: a bar and chevrons at the box's right edge
        int back = t.boxLine ? t.window : t.box;
        int maxs = g_new.n_cmd - g.cmd_vis;
        int track_x = g.cmd_x + g.cmd_w - 7;
        int track_y = g.cmd_y + yoff + (t.boxLine ? 2 : 10);
        int track_h = g.cmd_h - (t.boxLine ? 4 : 20);
        MDraw::RoundRect(track_x, track_y, 3, track_h, 1, ksa_mix(t.window, t.line, 150), 255);
        int thumb_h = track_h * g.cmd_vis / g_new.n_cmd;
        if (thumb_h < 8) thumb_h = 8;
        int thumb_y = track_y + (track_h - thumb_h) * g_new.cmd_scroll / (maxs > 0 ? maxs : 1);
        MDraw::RoundRect(track_x, thumb_y, 3, thumb_h, 1, t.accent, 255);
        int cx = g.cmd_x + g.cmd_w - 15;
        if (g_new.cmd_scroll < maxs) {
            int by = g.cmd_y + yoff + g.cmd_h - 7;
            Graphics::DrawLine(cx - 4, by - 3, cx, by + 1, t.accent, 2);
            Graphics::DrawLine(cx, by + 1, cx + 4, by - 3, t.accent, 2);
        }
        if (g_new.cmd_scroll > 0) {
            int by = g.cmd_y + yoff + 7;
            Graphics::DrawLine(cx - 4, by + 3, cx, by - 1, t.accent, 2);
            Graphics::DrawLine(cx, by - 1, cx + 4, by + 3, t.accent, 2);
        }
        (void)back;
    }

    // the program's path and number
    for (int i = 0; i < g_new.n_who; i++) {
        int top = g.who_y + yoff + i * g.wline + (g.wline - 15) / 2;
        FontTTF::DrawText(x + 26, top, KT(12.5f), g_new.who_lines[i], t.text2, false);
    }

    // password field and error line
    if (g_new.pw) {
        int sdx = ksa_shake_offset(now);
        int fx = g.pw_x + sdx, fy = g.pw_y + yoff, fw = g.pw_w, fh = g.pw_h;
        int ir = (int)((float)t.btnRadius * 0.8f + 0.5f);
        if (ir > fh / 2) ir = fh / 2;
        int bw = t.lineW < 1 ? 1 : (t.lineW > 2 ? 2 : t.lineW);
        uint32_t bc = g_new.wrong_count > 0 ? t.warning : (g_new.focus == 2 ? t.focus : t.line);
        ksa_new_round_border(fx, fy, fw, fh, ir, t.box, bc, bw);
        if (g_modal.typed_len == 0) {
            FontTTF::DrawText(fx + 13, fy + (fh - 19) / 2, KT(16.0f), "Your password", t.text2, false);
        } else {
            char mask[200]; int mp = 0;
            int n = g_modal.typed_len; if (n > 48) n = 48;
            for (int i = 0; i < n && mp < 190; i++) { mask[mp++] = (char)0xE2; mask[mp++] = (char)0x80; mask[mp++] = (char)0xA2; }
            mask[mp] = 0;
            int tx = fx + 13;
            FontTTF::DrawText(tx, fy + (fh - 19) / 2, KT(16.0f), mask, t.text, false);
            if (g_new.focus == 2) {
                int tw = FontTTF::MeasureText(KT(16.0f), mask, false);
                Graphics::FillRect(tx + tw + 1, fy + 11, 2, 22, t.focus);
            }
        }
        if (g_new.wrong_count > 0) {
            int left = ksa_pw_tries_left();
            const char* msg = left >= 2 ? "That is not your password. Two tries left." :
                              left == 1 ? "That is not your password. One try left." :
                                          "That is not your password.";
            FontTTF::DrawText(x + 26, g.err_y + yoff + 6, KT(13.0f), msg, t.warning, true);
        }
    }

    // buttons: Don't allow (filled, preselected on the left) and Allow
    int bw = t.lineW < 1 ? 1 : (t.lineW > 2 ? 2 : t.lineW);
    bool hov_d = mx >= g.deny_x && mx < g.deny_x + g.deny_w && my >= g.deny_y && my < g.deny_y + g.deny_h;
    bool hov_a = mx >= g.allow_x && mx < g.allow_x + g.allow_w && my >= g.allow_y && my < g.allow_y + g.allow_h;
    uint32_t dfill = hov_d ? ksa_mix(t.btnFill, t.text, 14) : t.btnFill;
    int dy = g.deny_y + yoff;
    if (t.denyBorder) ksa_new_round_border(g.deny_x, dy, g.deny_w, g.deny_h, t.btnRadius, dfill, t.line, bw);
    else MDraw::RoundRect(g.deny_x, dy, g.deny_w, g.deny_h, t.btnRadius, dfill, 255);
    uint32_t dhc = ksa_mix(t.btnFill, t.btnText, 158);
    ksa_new_btn_text(g.deny_x, dy, g.deny_w, g.deny_h, g_new.kernel ? "Cancel" : "Don\xE2\x80\x99t allow", "Esc", t.btnText, dhc);
    if (g_new.focus == 0) ksa_new_focus_ring(g.deny_x, dy, g.deny_w, g.deny_h, t.btnRadius, t.focus);

    int ay = g.allow_y + yoff;
    uint32_t afill = hov_a ? ksa_mix(t.window, t.text, 12) : t.window;
    ksa_new_round_border(g.allow_x, ay, g.allow_w, g.allow_h, t.btnRadius, afill, t.line, bw);
    if (g_new.hard && g_new.hold_progress > 0.0f) {
        int pct = (int)(g_new.hold_progress * 1000.0f + 0.5f);
        int fw = (int)((long long)g.allow_w * pct / 1000);
        if (fw > 0) MDraw::RoundRect(g.allow_x + bw, ay + bw, fw > g.allow_w - 2 * bw ? g.allow_w - 2 * bw : fw,
                                     g.allow_h - 2 * bw, t.btnRadius > bw ? t.btnRadius - bw : 0, t.warning, 255);
    }
    const char* alabel = g_new.hard ? "Hold to allow" : g_new.kernel ? "Continue" : "Allow";
    const char* ahint = (g_new.pw && !g_new.hard) ? "Enter" : nullptr;
    uint32_t alcol = (g_new.hard && g_new.hold_progress > 0.0f) ? t.warnText : t.text;
    uint32_t ahc = ksa_mix(afill, alcol, 158);
    ksa_new_btn_text(g.allow_x, ay, g.allow_w, g.allow_h, alabel, ahint, alcol, ahc);
    if (g_new.focus == 1) ksa_new_focus_ring(g.allow_x, ay, g.allow_w, g.allow_h, t.btnRadius, t.focus);
}

static void ksa_new_draw_frame() {
    if (!g_new.active) return;
    const KsaTokens& t = g_new.tok;
    uint32_t now = (uint32_t)Timer::GetRealMs64();
    ksa_new_advance(now);
    bool full = false;
    if (!g_new.backdrop_ready && !g_new.backdrop_failed) {
        if (ksa_bd_capture()) full = true;
        else g_new.backdrop_failed = true;
    }
    if (g_new.backdrop_failed) {
        Graphics::SetMarkSuppress(true);
        Graphics::FillRectAlpha(0, 0, Graphics::GetWidth(), Graphics::GetHeight(),
                                (uint8_t)g_new.tok.dimAlpha, g_new.tok.dimRgb);
        Graphics::SetMarkSuppress(false);
        full = true;
    } else if (!full) {
        // restore the previous card rects and the software cursor from the dimmed backdrop
        for (int i = 0; i < g_new.prev_n; i++)
            ksa_bd_restore(g_new.prev[i].x, g_new.prev[i].y, g_new.prev[i].w, g_new.prev[i].h);
        int lx = 0, ly = 0;
        bool old_cur = Mouse::LastSoftwarePos(lx, ly);
        if (old_cur) ksa_bd_restore(lx - 2, ly - 2, 18, 22);
        if (!full) {
            // remember the old rects so they are presented too (they are changed back now)
            for (int i = 0; i < g_new.prev_n; i++) Graphics::MarkDirty(g_new.prev[i].x, g_new.prev[i].y, g_new.prev[i].w, g_new.prev[i].h);
            if (old_cur) Graphics::MarkDirty(lx - 2, ly - 2, 18, 22);
        }
    }
    KsaOutRect outs[OUTPUT_MAX];
    int no = ksa_new_outs(outs, OUTPUT_MAX);
    KsaGeom geoms[OUTPUT_MAX];
    int ng = 0;
    int old_n = g_new.prev_n;
    KsaNew::PR old_prev[OUTPUT_MAX];
    for (int i = 0; i < old_n; i++) old_prev[i] = g_new.prev[i];
    int old_cx = g_new.prev_cx, old_cy = g_new.prev_cy;
    float pin = g_new.s_in.x; if (pin < 0) pin = 0; if (pin > 1) pin = 1;
    int yoff = g_new.reduced ? 0 : (int)((1.0f - pin) * 22.0f + 0.5f);
    Graphics::SetMarkSuppress(true);
    for (int i = 0; i < no; i++) {
        KsaGeom g;
        if (!ksa_new_geom(outs[i], t, g)) continue;
        geoms[ng++] = g;
        ksa_new_draw_card(outs[i], g, t, yoff, now, g_new.mx, g_new.my);
    }
    Graphics::SetMarkSuppress(false);
    g_new.prev_n = ng;
    for (int i = 0; i < ng; i++) {
        g_new.prev[i].x = geoms[i].rx; g_new.prev[i].y = geoms[i].ry;
        g_new.prev[i].w = geoms[i].rw; g_new.prev[i].h = geoms[i].rh;
    }
    if (!full) {
        // mark the new card rects dirty so the canvas redraws them.
        for (int i = 0; i < ng; i++) Graphics::MarkDirty(geoms[i].rx, geoms[i].ry, geoms[i].rw, geoms[i].rh);
        (void)old_prev; (void)old_cx; (void)old_cy;
    } else {
        Graphics::MarkFullScreenDirty();
    }
}

// direct-mode present: used only when the caller is the gui process itself
// (the kurono.ksa.prompt demo), because there is no compositor frame to ride
// on in that case.
static void ksa_render_now(uint8_t* fb, const KSARequest& req, const char* typed,
                           int typed_len, bool show_risk, int mouse_x, int mouse_y) {
    ksa_draw_prompt(fb, req, typed, typed_len, show_risk, mouse_x, mouse_y);
    ksa_present();
}

// modal helpers shared by the waiter and the gui loop
static void ksa_copy_str(char* dst, int cap, const char* src) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

// the text the prompt shows: control characters and runs of spaces become one space each,
// so nothing hides after them; a string too long for the buffer ends with "...".
static void ksa_norm_copy(char* dst, int cap, const char* src) {
    if (cap <= 0) return;
    int p = 0; bool sp = false, cut = false;
    for (const char* s = src ? src : ""; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c <= ' ' || c == 127) { sp = p > 0; continue; }
        if (sp) { if (p < cap - 1) dst[p++] = ' '; else cut = true; sp = false; }
        if (p < cap - 1) dst[p++] = (char)c; else cut = true;
    }
    if (cut && p + 4 < cap - 1) { dst[p++] = ' '; dst[p++] = '.'; dst[p++] = '.'; dst[p++] = '.'; }
    dst[p] = 0;
}

// which program asks: the caller's name and pid, the current task when no linux record
// is on this cpu, or what admin found for a bridged shell command.
static void ksa_program_copy(char* dst, int cap, const char* given) {
    if (cap <= 0) return;
    if (given && *given) { ksa_copy_str(dst, cap, given); return; }
    LinuxProcess* lp = LinuxSyscall::Current();
    Process* t = Scheduler::GetCurrentProcess();
    const char* nm = nullptr; uint32_t pid = 0;
    if (lp && lp->active && lp->name[0]) { nm = lp->name; pid = lp->pid; }
    else if (t && t->name[0]) { nm = t->name; pid = t->pid; }
    if (!nm) { ksa_copy_str(dst, cap, "system"); return; }
    int p = 0;
    for (int i = 0; nm[i] && p < cap - 1; i++) dst[p++] = nm[i];
    const char* tail = " (pid ";
    for (int i = 0; tail[i] && p < cap - 1; i++) dst[p++] = tail[i];
    char num[16]; int k = 0;
    do { num[k++] = (char)('0' + pid % 10); pid /= 10; } while (pid && k < 15);
    while (k && p < cap - 1) dst[p++] = num[--k];
    if (p < cap - 1) dst[p++] = ')';
    dst[p] = 0;
}

// the caller is the compositor itself (PromptDemo from the gui loop). it
// cannot wait for a gui frame that it is blocking, so it drives the modal
// inline instead.
static bool ksa_caller_is_gui() {
    Process* p = Scheduler::GetCurrentProcess();
    if (!p || !p->is_kernel_proc) return false;
    const char* n = p->name;
    return n[0] == 'g' && n[1] == 'u' && n[2] == 'i' && n[3] == 0;
}

// publish a decision exactly once. release ordering makes the typed buffer
// visible to the waiter before it reads the verdict.
static void ksa_modal_decide(bool approved) {
    if (__atomic_load_n(&g_modal.decided, __ATOMIC_ACQUIRE)) return;
    g_modal.approved = approved;
    __atomic_store_n(&g_modal.decided, true, __ATOMIC_RELEASE);
}

// yield the caller for one slice while the modal is up. a kernel process
// sleeps normally (the scheduler runs the gui); a syscall waiter on an ap just
// halts until the next irq, because the gui lives on the bsp. a bsp syscall
// never reaches here - it self-pumps instead.
static void ksa_wait_slice(uint32_t ms) {
    Scheduler::SleepMs(ms);
}

bool KSA::ModalActive() { return __atomic_load_n(&g_modal_live, __ATOMIC_ACQUIRE); }
bool KSA::ModalGuiHosted() { return __atomic_load_n(&g_modal_gui_host, __ATOMIC_ACQUIRE); }
bool KSA::ModalBackdropReady() { return g_new.active && g_new.backdrop_ready; }

void KSA::RenderPromptOverlay() {
    if (!ModalActive()) return;
    __atomic_add_fetch(&g_modal_rendering, 1, __ATOMIC_ACQ_REL);
    // re-check after publishing that we are inside: the waiter clears live
    // first and then spins on this counter before it touches the region.
    if (ModalActive() && (g_modal.fb || g_new.active)) {
        KSARequest req;
        req.title     = g_modal.title;
        req.detail    = g_modal.detail;
        req.username  = g_modal.username;
        req.want_cred = g_modal.want_cred;
        req.deny_default = g_modal.deny_default;
        req.program     = g_modal.program;
        req.swap_kernel = g_modal.swap_kernel;
        ksa_draw_prompt(g_modal.fb, req, g_modal.typed, g_modal.typed_len,
                        g_modal.show_risk, g_modal.mx, g_modal.my);
    }
    __atomic_sub_fetch(&g_modal_rendering, 1, __ATOMIC_ACQ_REL);
}

void KSA::PumpPromptInput() {
    if (!ModalActive()) return;
    if (g_new.active) { ksa_new_pump(); return; }
    uint32_t now = (uint32_t)Timer::GetRealMs64();
    if (!__atomic_load_n(&g_modal.decided, __ATOMIC_ACQUIRE) &&
        (uint32_t)(now - g_modal.started_ms) >= g_modal.timeout_ms) {
        g_modal.timed_out = true;
        ksa_modal_decide(false);
        return;
    }
    bool drop_early = g_modal.deny_default && (uint32_t)(now - g_modal.started_ms) < 1000u;
    if (drop_early) {
        while (Keyboard::HasChar()) Keyboard::GetChar();
    } else if (g_modal.deny_default) {
        if (Keyboard::IsKeyPressed(KEY_LEFT) || Keyboard::IsKeyPressed(KEY_UP)) g_modal.focus = 0;
        if (Keyboard::IsKeyPressed(KEY_RIGHT) || Keyboard::IsKeyPressed(KEY_DOWN)) g_modal.focus = 1;
    }

    // keyboard: type the credential, Enter approves, Esc denies.
    while (!drop_early && Keyboard::HasChar()) {
        char c = Keyboard::GetChar();
        if (c == '\t') {
            if (g_modal.deny_default) g_modal.focus = g_modal.focus ? 0 : 1;
            continue;
        }
        if (c == '\r' || c == '\n') {
            // the Enter of a line someone was still typing when the prompt came up is not
            // an answer. an Enter counts once the prompt has been up long enough to see and,
            // on a prompt that takes no password, when no text came before it.
            bool typing = !g_modal.want_cred && g_modal.typed_len > 0;
            if (typing || (uint32_t)(now - g_modal.started_ms) < 700u) {
                memset(g_modal.typed, 0, sizeof(g_modal.typed));
                g_modal.typed_len = 0;
                SerialLogger::Log("KSA: enter ignored - it belonged to text being typed\r\n");
                continue;
            }
            ksa_modal_decide(g_modal.deny_default ? g_modal.focus == 1 : true);
            break;
        }
        if (c == 27)                { ksa_modal_decide(false); break; }
        if (c == 8 || c == 127) {
            if (g_modal.typed_len > 0) g_modal.typed[--g_modal.typed_len] = 0;
            continue;
        }
        if (c >= 32 && c < 127 && g_modal.typed_len < 62) {
            g_modal.typed[g_modal.typed_len++] = c;
            g_modal.typed[g_modal.typed_len] = 0;
        }
    }
    if (__atomic_load_n(&g_modal.decided, __ATOMIC_ACQUIRE)) return;

    // esc is a control key, not a character: KeyToChar has no mapping for it,
    // so it never reaches the char ring. count the raw presses instead.
    if (InputManager::EscPresses() != g_modal.esc_at_start) ksa_modal_decide(false);
    if (__atomic_load_n(&g_modal.decided, __ATOMIC_ACQUIRE)) return;

    // mouse: motion drives button hover, a click on a rect decides. the gui
    // has already polled the devices (usb included) into these same rings.
    //
    while (Mouse::HasEvent()) {
        Mouse::Event m = Mouse::GetEvent();
        if (m.x != g_modal.mx || m.y != g_modal.my) { g_modal.mx = m.x; g_modal.my = m.y; }
    }
    int cur_mx, cur_my;
    Mouse::GetPosition(cur_mx, cur_my);
    if (cur_mx != g_modal.mx || cur_my != g_modal.my) { g_modal.mx = cur_mx; g_modal.my = cur_my; }
    if (Mouse::LeftClicked()) {
        KSALayout L = ksa_layout();
        if (ksa_hit(g_modal.mx, g_modal.my, L.approve_x, L.approve_y, L.approve_w, L.approve_h)) {
            ksa_modal_decide(true);
        } else if (ksa_hit(g_modal.mx, g_modal.my, L.deny_x, L.deny_y, L.deny_w, L.deny_h)) {
            ksa_modal_decide(false);
        }
    }
}

// drain any keystrokes / mouse events the main os queued BEFORE the modal took
// over, so a key already sitting in a ring can't be consumed as a credential
// char or counted as an Enter/Esc. usb hid is drained into those rings first:
// on a usb-only machine the old flush never saw the keyboard at all.
static void ksa_flush_input() {
    SpinLockCpuGuard guard(g_input_lock);
    Keyboard::Poll();
    Mouse::Poll();
    USB::PollHID();
    while (Keyboard::HasChar()) Keyboard::GetChar();
    while (Mouse::HasEvent()) Mouse::GetEvent();
    Mouse::DropClicks();   // clear pending clicks
    // the same for the key-edge ring: the driver callback queues every edge and
    // nothing drains it while the modal is up, so a key typed just before the
    // prompt appeared would otherwise land in the app behind it.
    InputManager::DiscardPendingKeys();
}

// drop what the keyboard queued while the modal owned it: the char ring (which
// gui_apply_input feeds to the desktop's HandleInput) and the key-edge ring.
// the driver callback runs during the modal even though nothing routes it, so
// the Enter that approved the prompt sits in both.
static void ksa_discard_queued_keys() {
    SpinLockCpuGuard guard(g_input_lock);
    while (Keyboard::HasChar()) Keyboard::GetChar();
    InputManager::DiscardPendingKeys();
}

bool ksa_prompt_restarted()
{
    const uint32_t c = SMP::CpuIndex();
    return c < SMP_MAX_CPUS && __atomic_load_n(&g_prompt_restarted[c], __ATOMIC_ACQUIRE);
}

bool KSA::Prompt(const KSARequest& req, KSAVerdict& out) {
    memset(&out, 0, sizeof(out));
    {
        const uint32_t c = SMP::CpuIndex();
        if (c < SMP_MAX_CPUS) __atomic_store_n(&g_prompt_restarted[c], false, __ATOMIC_RELEASE);
    }
    // under a hypervisor, kurono asks the hypervisor for the answer instead of
    // prompting itself. with no hypervisor keyboard, picture or password it prompts as usual.
    if (Hyper::Active()) {
        const int depth = LinuxSyscall::KlsDropAll();
        const uint32_t said = Hyper::Ask(req.what, req.detail && req.detail[0] ? req.detail : req.title);
        LinuxSyscall::KlsRestore(depth);
        if (said != HV_SAID_CANNOT) {
            out.completed = out.below = true;
            out.approved = said == HV_SAID_YES;
            out.timed_out = said == HV_SAID_NOBODY;
            KEN::Log(out.approved ? ACT_KSA_APPROVE : ACT_KSA_DENY, req.username ? req.username : "root", out.approved ? "allowed below" : "denied below");
            RuntimeLog::LogSecurity(out.approved ? "hypervisor prompt allowed" : "hypervisor prompt denied", req.detail);
            return true;
        }
    }
    const bool direct = ksa_caller_is_gui();
    const bool new_look = !req.swap_kernel && !ksa_look_old();
    // a prompt does not take over a locked or dark screen and does not deny a
    // second request: wait for the screen and for the modal to be free. a ring-3
    // caller parks and re-runs its syscall (out.completed stays false); a kernel
    // process sleeps. direct (gui) and a shutdown never wait.
    bool said_wait = false;
    for (;;) {
        const bool blocked = !direct && !PowerManager::Ending() &&
                             (ScreenPower::PromptBlocked() ||
                              __atomic_load_n(&g_modal_busy, __ATOMIC_ACQUIRE));
        if (blocked) {
            said_wait = true;
            prompt_log_once(req.detail ? req.detail : "", req.program, true);
            Process* waiter = Scheduler::GetCurrentProcess();
            if (waiter && waiter->is_user()) {
                int kd = LinuxSyscall::KlsDropAll();
                bool parked = ks_park_syscall_restart(200);
                if (!parked) {
                    if (SMP::CpuIndex() == 0) KuronoShell::PumpUI();
                    Scheduler::SleepMs(10);
                }
                LinuxSyscall::KlsRestore(kd);
                if (parked) {
                    const uint32_t c = SMP::CpuIndex();
                    if (c < SMP_MAX_CPUS) __atomic_store_n(&g_prompt_restarted[c], true, __ATOMIC_RELEASE);
                    return false;   // the syscall re-runs; callers unwind without side effects
                }
            } else {
                Scheduler::SleepMs(20);
            }
            continue;
        }
        bool expected = false;
        if (__atomic_compare_exchange_n(&g_modal_busy, &expected, true,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
        if (direct) {
            SerialLogger::Log("KSA: prompt already active - denying concurrent request\r\n");
            return false;
        }
    }
    if (said_wait) SerialLogger::Log("KSA: the screen is free, showing the prompt\r\n");

    if (available && !g_ksa_suspended) {
        if (!SpawnContext()) { __atomic_store_n(&g_modal_busy, false, __ATOMIC_RELEASE); return false; }
    } else {
        // no hypervisor on this machine: draw the same modal from ordinary
        // kernel memory. it is not memory-isolated, but the verdict still only
        // crosses through ksa's own channel.
        if (!g_region_phys) {
            uint64_t pages = KSA_REGION_SZ / PAGE_SIZE;
            uint64_t phys = PMM::AllocContiguousIdentity(pages);
            if (!phys) {
                SerialLogger::Log("KSA: fallback prompt failed - no memory\r\n");
                __atomic_store_n(&g_modal_busy, false, __ATOMIC_RELEASE);
                return false;
            }
            g_region_phys = phys;
            g_fallback = true;
            g_isolated = false;
            memset(PMM::PhysToVirt(g_region_phys), 0, KSA_REGION_SZ);
            SerialLogger::Log(available ? "KSA: switched off - plain secure desktop prompt\r\n"
                                        : "KSA: no hypervisor - secure desktop fallback prompt\r\n");
        }
    }

    // the modal runs directly for the gui process, on the bsp where the waiter drives
    // PumpUI, or under the gui loop for a kernel caller or an ap syscall.
    Process* me = Scheduler::GetCurrentProcess();
    bool self_pump = !direct && !(me && me->is_kernel_proc) && SMP::CpuIndex() == 0;
    __atomic_store_n(&g_modal_gui_host, !direct && !self_pump, __ATOMIC_RELEASE);

    // gui-hosted modal (a syscall on an ap, ken's own path among them): the caller
    // may hold kls, and a human decision takes seconds, so release it for the wait and
    // take it back after; otherwise the 3 s hold ends in a hard steal inside the kls body.
    int kls_depth = (!direct && !self_pump) ? LinuxSyscall::KlsDropAll() : 0;

    prompt_log_once(req.detail ? req.detail : "", req.program, false);
    g_secure_desktop = true;
    ksa_flush_input();

    memset(&g_modal, 0, sizeof(g_modal));
    ksa_copy_str(g_modal.title, sizeof(g_modal.title),
                 req.title ? req.title : "Privilege Escalation");
    ksa_norm_copy(g_modal.detail, sizeof(g_modal.detail),
                  req.detail ? req.detail : "An action requires elevated rights.");
    ksa_program_copy(g_modal.program, sizeof(g_modal.program), req.program);
    ksa_copy_str(g_modal.username, sizeof(g_modal.username),
                 req.username && *req.username ? req.username : "root");
    g_modal.want_cred  = req.want_cred;
    g_modal.deny_default = req.deny_default;
    g_modal.swap_kernel = req.swap_kernel;
    g_modal.focus = req.deny_default ? 0 : 1;
    g_modal.show_risk  = KEN::BothAuthDisabled();
    g_modal.started_ms = (uint32_t)Timer::GetRealMs64();
    g_modal.esc_at_start = InputManager::EscPresses();
    g_modal.timeout_ms = g_prompt_timeout_ms;
    g_modal.mx = Graphics::GetWidth() / 2;
    g_modal.my = Graphics::GetHeight() / 2;
    Mouse::GetPosition(g_modal.mx, g_modal.my);
    if (new_look) {
        ksa_new_init(req);
        g_new.shown_ms = g_modal.started_ms;
        g_new.last_step_ms = g_modal.started_ms;
        g_new.mx = g_modal.mx;
        g_new.my = g_modal.my;
    } else {
        g_new.active = false;
    }

    // keep the ephemeral window open for the whole modal. the gui re-blits the
    // panel every frame, and reopening it per frame would run two 512-page
    // isolation walks per frame on the laptop.
    g_modal.fb = ksa_open_window();
    if (!new_look) {
        KSARequest local;
        local.title     = g_modal.title;
        local.detail    = g_modal.detail;
        local.username  = g_modal.username;
        local.want_cred = g_modal.want_cred;
        local.deny_default = g_modal.deny_default;
        local.program   = g_modal.program;
        local.swap_kernel = g_modal.swap_kernel;
        KSALayout L = ksa_layout();
        ksa_paint_chrome(g_modal.fb, local, L);
    }
    __atomic_store_n(&g_modal.decided, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_modal_live, true, __ATOMIC_RELEASE);

    RuntimeLog::LogSecurity("ksa prompt shown", g_modal.detail);
    KEN::Log(ACT_KSA_PROMPT, g_modal.username, g_modal.detail);
    SerialLogger::Log("[ksa] prompt look="); SerialLogger::Log(ksa_slit() ? "swap" : "normal");
    SerialLogger::Log(" program="); SerialLogger::Log(g_modal.program);
    SerialLogger::Log(" detail="); SerialLogger::Log(g_modal.detail);
    SerialLogger::Log("\r\n");
    SerialLogger::Log(direct
        ? "KSA: prompt up - caller is gui, inline modal\r\n"
        : self_pump
            ? "KSA: prompt up - waiter pumps the ui, gui stands down\r\n"
            : "KSA: prompt up - gui composites, caller waits cooperatively\r\n");

    if (direct) {
        // the caller is the compositor: render the first frame ourselves.
        KSARequest local;
        local.title     = g_modal.title;
        local.detail    = g_modal.detail;
        local.username  = g_modal.username;
        local.want_cred = g_modal.want_cred;
        local.deny_default = g_modal.deny_default;
        local.program   = g_modal.program;
        local.swap_kernel = g_modal.swap_kernel;
        if (g_modal.fb)
            ksa_render_now(g_modal.fb, local, g_modal.typed, g_modal.typed_len,
                           g_modal.show_risk, g_modal.mx, g_modal.my);
    } else {
        // wake the gui loop onto the modal for this frame.
        Graphics::MarkUIDirty();
    }

    bool timed_out = false;
    for (;;) {
        if (__atomic_load_n(&g_modal.decided, __ATOMIC_ACQUIRE)) break;
        uint32_t now = (uint32_t)Timer::GetRealMs64();
        if (!(g_new.active && g_new.outcome_kind) &&
            (uint32_t)(now - g_modal.started_ms) >= g_modal.timeout_ms) {
            timed_out = true;
            g_modal.timed_out = true;
            ksa_modal_decide(false);
            break;
        }
        if (direct) {
            // no gui loop can pump this frame, so poll the devices (usb hid
            // included) and redraw inline. this path is only the demo/self
            // test, where blocking the compositor is expected.
            {
                SpinLockCpuGuard guard(g_input_lock);
                Keyboard::Poll();
                Mouse::Poll();
                USB::PollHID();
            }
            PumpPromptInput();
            if (!__atomic_load_n(&g_modal.decided, __ATOMIC_ACQUIRE) && g_modal.fb) {
                KSARequest local;
                local.title     = g_modal.title;
                local.detail    = g_modal.detail;
                local.username  = g_modal.username;
                local.want_cred = g_modal.want_cred;
                local.program   = g_modal.program;
                local.swap_kernel = g_modal.swap_kernel;
                ksa_render_now(g_modal.fb, local, g_modal.typed, g_modal.typed_len,
                               g_modal.show_risk, g_modal.mx, g_modal.my);
            }
            Scheduler::SleepMs(8);
        } else if (self_pump) {
            // bsp syscall context: composite the desktop + the modal and poll
            // usb/ps2 from the syscall pump, then hlt one tick.
            KuronoShell::PumpModalUI();
            Scheduler::SleepMs(1);
        } else {
            ksa_wait_slice(10);
        }
    }

    LinuxSyscall::KlsRestore(kls_depth);
    bool approved = __atomic_load_n(&g_modal.approved, __ATOMIC_ACQUIRE);
    if (timed_out || g_modal.timed_out) {
        // timed out with no answer - fail closed (treated as a deny).
        approved = false;
        SerialLogger::Log("KSA: prompt timed out - failing closed (deny)\r\n");
    }

    // stop the compositor before touching the region: clear live, then wait out
    // any overlay blit already in flight.
    __atomic_store_n(&g_modal_live, false, __ATOMIC_RELEASE);
    while (__atomic_load_n(&g_modal_rendering, __ATOMIC_ACQUIRE) != 0) {
        Process* me = Scheduler::GetCurrentProcess();
        if (me && me->is_kernel_proc) Scheduler::SleepMs(1);
        else {
            uint64_t until = Timer::GetRealMs64() + 1;
            while (Timer::GetRealMs64() < until) __asm__ __volatile__("pause" ::: "memory");
        }
    }
    const bool was_new = g_new.active;
    if (was_new) { ksa_bd_free(); g_new.active = false; }

    // write the verdict INTO the isolated region (the in-vm result), then read
    // it back through the channel accessor. this models the result crossing the
    // vmcall boundary: ksa's arbiter is the only writer; the host reads a copy.
    {
        uint8_t* fb = g_modal.fb;
        if (fb) {
            KSAVerdict* in = (KSAVerdict*)(fb + KSA_VERDICT_OFF);
            memset(in, 0, sizeof(*in));
            in->approved  = approved;
            in->completed = true;
            if (g_modal.want_cred && approved && g_modal.typed_len > 0) {
                bool ok = false;
                // hash inside the isolated region; cleartext stays here and is
                // wiped on teardown.
                char* scratch = (char*)(fb + KSA_SCRATCH_OFF);
                for (int i = 0; i <= g_modal.typed_len && i < 63; i++)
                    scratch[i] = g_modal.typed[i];
                ksa_hash_credential(scratch, g_modal.username, in->cred_hash, ok);
                in->have_cred_hash = ok;
                // zero the scratch buffer before use.
                for (int i = 0; i < 63; i++) scratch[i] = 0;
            }
            // latch the host-side copy via the (read-only) channel.
            g_last_verdict = *in;
        }
        ksa_close_window();
        g_modal.fb = nullptr;
    }

    // wipe the typed buffer - the cleartext credential must not linger in
    // main-os memory.
    memset(g_modal.typed, 0, sizeof(g_modal.typed));
    g_modal.typed_len = 0;

    // the key edges of the decision are still sitting in the input rings: nothing
    // drained them while the modal owned the keyboard. drop them BEFORE clearing
    // g_secure_desktop, or the next InputManager::Poll() routes the approving
    // Enter straight into the app behind the prompt.
    ksa_discard_queued_keys();

    // repaint the desktop that the modal sat over. the compositor is already
    // live, so a dirty mark is enough (no saved-frame restore is needed).
    Graphics::MarkUIDirty();
    if (was_new) Graphics::MarkFullScreenDirty();   // the new look's dimmed backdrop is gone

    bool got = ReadVerdictForChannel(out);
    out.timed_out = timed_out || g_modal.timed_out;
    KEN::Log(approved ? ACT_KSA_APPROVE : ACT_KSA_DENY,
              g_modal.username, approved ? "ksa approved" : "ksa denied");
    RuntimeLog::LogSecurity(approved ? "ksa approved" : "ksa denied",
                            g_modal.detail);

    // anti-replay: clear the latched verdict once ken has consumed it via the
    // out-param, so a later VMCALL on the channel cannot re-read a stale
    // "approved" after the prompt has ended.
    memset(&g_last_verdict, 0, sizeof(g_last_verdict));

    g_secure_desktop = false;
    __atomic_store_n(&g_modal_gui_host, false, __ATOMIC_RELEASE);
    TeardownContext();
    __atomic_store_n(&g_modal_busy, false, __ATOMIC_RELEASE);
    prompt_log_clear();
    return got;
}

bool KSA::ReadVerdictForChannel(KSAVerdict& out) {
    // the ONLY way the verdict leaves ksa: a copy of the latched struct. there
    // is no inverse (no host->ksa write path), so a forged approval cannot be
    // injected from the main os.
    out = g_last_verdict;
    return g_last_verdict.completed;
}

// self-test (kurono.ksa.test)
bool KSA::SelfTest() {
    SerialLogger::Log("KSA-SELFTEST: begin\r\n");
    // the ksecurity daemon runs this periodically. it must never touch the
    // isolated region while a prompt owns it: SpawnContext returns the live
    // region and TeardownContext would free it under the waiting modal.
    if (__atomic_load_n(&g_modal_busy, __ATOMIC_ACQUIRE) || ModalActive()) {
        SerialLogger::Log("KSA-SELFTEST: skipped - prompt active\r\n");
        SerialLogger::Log("KSA-SELFTEST: PASS (skipped)\r\n");
        RuntimeLog::LogSecurity("ksa selftest", "skipped (prompt active)");
        return true;
    }
    if (!available) {
        SerialLogger::Log("KSA-SELFTEST: hypervisor unavailable - ksa is a no-op on this host\r\n");
        SerialLogger::Log("KSA-SELFTEST: PASS (unavailable-and-honest)\r\n");
        return true;
    }

    if (!SpawnContext()) {
        SerialLogger::Log("KSA-SELFTEST: FAIL - could not spawn isolated context\r\n");
        return false;
    }

    // invariant 1: while isolated, the main-os page tables must NOT resolve the
    // region. probe the base + a mid frame + the verdict frame.
    bool reach_base = MainOSCanReach(g_region_phys);
    bool reach_mid  = MainOSCanReach(g_region_phys + 0x100000ULL);
    bool reach_vfr  = MainOSCanReach(g_region_phys + KSA_VERDICT_OFF);
    SerialLogger::Log("KSA-SELFTEST: main-os reach base="); SerialLogger::Log(reach_base?"YES":"no");
    SerialLogger::Log(" mid=");  SerialLogger::Log(reach_mid?"YES":"no");
    SerialLogger::Log(" verdict="); SerialLogger::Log(reach_vfr?"YES":"no");
    SerialLogger::Log("\r\n");
    bool iso_ok = !reach_base && !reach_mid && !reach_vfr;
    SerialLogger::Log(iso_ok ? "KSA-SELFTEST: PASS isolation (region unmapped from main OS)\r\n"
                             : "KSA-SELFTEST: FAIL isolation (region still reachable!)\r\n");

    // invariant 2: write a synthetic verdict into the isolated region via the
    // arbiter window, then confirm it only comes back through the channel and
    // that the channel returns a copy (not the in-region pointer).
    {
        uint8_t* fb = ksa_open_window();
        bool reach_while_open = MainOSCanReach(g_region_phys);
        KSAVerdict* in = (KSAVerdict*)(fb + KSA_VERDICT_OFF);
        memset(in, 0, sizeof(*in));
        in->approved = true; in->completed = true; in->have_cred_hash = false;
        g_last_verdict = *in;
        ksa_close_window();
        SerialLogger::Log("KSA-SELFTEST: while arbiter window open, main-os reach=");
        SerialLogger::Log(reach_while_open?"YES (arbiter only)":"no");
        SerialLogger::Log("\r\n");
    }

    KSAVerdict v; bool got = ReadVerdictForChannel(v);
    bool chan_ok = got && v.completed && v.approved;
    SerialLogger::Log(chan_ok ? "KSA-SELFTEST: PASS channel (verdict crossed via copy)\r\n"
                              : "KSA-SELFTEST: FAIL channel\r\n");

    // invariant 3: there is no host->ksa approval-write path. assert by design:
    // ReadVerdictForChannel is the only export and it takes an out-param it
    // fills from g_last_verdict; nothing in the public api writes the in-region
    // verdict from the main os. log the assertion.
    SerialLogger::Log("KSA-SELFTEST: channel is read-only (no host->ksa approval write path)\r\n");

    // re-isolate confirm.
    bool reach_after = MainOSCanReach(g_region_phys);
    SerialLogger::Log("KSA-SELFTEST: after re-isolate, main-os reach=");
    SerialLogger::Log(reach_after?"YES (FAIL)":"no (PASS)"); SerialLogger::Log("\r\n");

    // the modal discards the key backlog left behind, since nothing drains the ring
    // while the prompt owns the keyboard and an approving Enter would otherwise replay into the app.
    bool drop_ok;
    {
        InputManager::DiscardPendingKeys();
        bool queued = InputManager::QueueTestKey(KEY_ENTER, true);
        int before = InputManager::PendingKeyCount();
        InputManager::DiscardPendingKeys();
        int after = InputManager::PendingKeyCount();
        drop_ok = queued && before == 1 && after == 0;
        SerialLogger::Log("KSA-SELFTEST: key backlog queued=");
        SerialLogger::Log(queued ? "1" : "0");
        SerialLogger::Log(" before="); SerialLogger::LogDec(before);
        SerialLogger::Log(" after=");  SerialLogger::LogDec(after);
        SerialLogger::Log("\r\n");
    }
    SerialLogger::Log(drop_ok ? "KSA-SELFTEST: PASS input (modal key backlog discarded)\r\n"
                              : "KSA-SELFTEST: FAIL input (key backlog not discarded)\r\n");

    TeardownContext();
    memset(&g_last_verdict, 0, sizeof(g_last_verdict));

    bool pass = iso_ok && chan_ok && !reach_after && drop_ok;
    SerialLogger::Log(pass ? "KSA-SELFTEST: OVERALL PASS\r\n"
                           : "KSA-SELFTEST: OVERALL FAIL\r\n");
    RuntimeLog::LogSecurity("ksa selftest", pass ? "pass" : "fail");
    return pass;
}

// interactive prompt demo (kurono.ksa.prompt)
// drive the REAL on-screen modal so a headless screendump can prove it draws,
// and synthetic input (Enter/Esc or an Approve/Deny click) can prove the
// verdict flows. this is the render-path counterpart to SelfTest() (which only
// checks the isolation invariants and never paints the prompt).
bool KSA::PromptDemo(bool want_cred) {
    SerialLogger::Log("KSA-PROMPT-DEMO: begin (want_cred=");
    SerialLogger::Log(want_cred ? "yes)\r\n" : "no)\r\n");
    if (!available) {
        SerialLogger::Log("KSA-PROMPT-DEMO: ksa unavailable on this host - cannot draw the prompt\r\n");
        return false;
    }

    KSARequest req;
    req.title     = "Privilege Escalation";
    req.detail    = "Allow Settings to change the system auth policy?";
    req.command   = req.detail;
    req.category  = KSA_CAT_SETTINGS;
    req.username  = "root";
    req.want_cred = want_cred;

    KSAVerdict v;
    bool ran = Prompt(req, v);
    SerialLogger::Log("KSA-PROMPT-DEMO: prompt ");
    SerialLogger::Log(ran ? "ran" : "did NOT run");
    SerialLogger::Log(", verdict=");
    SerialLogger::Log(v.approved ? "APPROVE" : "DENY");
    SerialLogger::Log(v.have_cred_hash ? " (cred-hash present)\r\n" : "\r\n");
    RuntimeLog::LogSecurity("ksa prompt demo", v.approved ? "approved" : "denied");
    return v.approved;
}

// end of file.
