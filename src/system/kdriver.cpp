// kos driver: see kdriver.h.
#include "kdriver.h"
#include "ktools.h"
#include "../kernel/kld_auto.h"
#include "../kernel/kld_supervisor.h"
#include "../kernel/kld_broker.h"
#include "../kernel/kld_touch.h"
#include "../kernel/kld_audio.h"
#include "../kernel/kld_display.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../fs/kvfs.h"
#include "../proc/scheduler.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/hda.h"
#include "../drivers/usb_audio.h"
#include "../drivers/usb.h"
#include "../drivers/nvme.h"
#include "../drivers/e1000.h"
#include "../drivers/audio_server.h"
#include "../drivers/outputs.h"
#include "../net/network.h"
#include "../security/admin.h"
#include "../system/ui_config.h"

namespace KDriver {
namespace {

int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
bool seq(const char* a, const char* b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
bool starts(const char* s, const char* p)
{
    if (!s || !p) return false;
    while (*p) if (*s++ != *p++) return false;
    return true;
}
int app(char* out, int p, int mx, const char* s)
{
    while (s && *s && p < mx - 1) out[p++] = *s++;
    if (mx > 0) out[p < mx ? p : mx - 1] = 0;
    return p;
}
int appn(char* out, int p, int mx, long long v)
{
    char t[24]; int n = 0; bool neg = v < 0;
    unsigned long long u = neg ? (unsigned long long)(-v) : (unsigned long long)v;
    if (!u) t[n++] = '0';
    while (u && n < 23) { t[n++] = (char)('0' + u % 10); u /= 10; }
    char r[26]; int k = 0;
    if (neg) r[k++] = '-';
    while (n) r[k++] = t[--n];
    r[k] = 0;
    return app(out, p, mx, r);
}
int apppad(char* out, int p, int mx, const char* s, int w)
{
    int st = p;
    p = app(out, p, mx, s ? s : "");
    while (p - st < w && p < mx - 1) out[p++] = ' ';
    if (mx > 0) out[p < mx ? p : mx - 1] = 0;
    return p;
}
bool contains_ci(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    for (; *hay; hay++) {
        int i = 0;
        while (needle[i] && hay[i] && ((hay[i] | 32) == (needle[i] | 32))) i++;
        if (!needle[i]) return true;
    }
    return false;
}

const char* plain_for_family(const char* f)
{
    if (!f) return "";
    if (seq(f, "i2chid")) return "touchpad";
    if (seq(f, "iwlwifi") || seq(f, "mt7921e") || seq(f, "mt7925") || seq(f, "ath11k") ||
        seq(f, "ath12k") || seq(f, "rtw89") || seq(f, "hwsim")) return "wifi";
    if (seq(f, "btusb")) return "bluetooth";
    if (seq(f, "sndhda") || seq(f, "sndusb") || seq(f, "sof")) return "sound";
    if (seq(f, "uvc")) return "webcam";
    if (seq(f, "drmcirrus") || seq(f, "bochs") || seq(f, "i915") || seq(f, "nouveau") ||
        seq(f, "virtio_gpu")) return "graphics";
    if (seq(f, "e1000e") || seq(f, "rtl8139") || seq(f, "e1000") || seq(f, "igb") ||
        seq(f, "r8169") || seq(f, "igc") || seq(f, "tg3") || seq(f, "atlantic") ||
        seq(f, "alx") || seq(f, "pcnet32") || seq(f, "ne2k_pci") || seq(f, "vmxnet3") ||
        seq(f, "virtio_net") || seq(f, "usbnet")) return "network";
    if (seq(f, "usbxhci")) return "usb-host";
    if (seq(f, "usb_storage") || seq(f, "ahci") || seq(f, "virtio_blk")) return "storage";
    if (seq(f, "usbserial")) return "usb-serial";
    return f;
}
bool is_graphics_family(const char* f)
{
    return seq(f, "drmcirrus") || seq(f, "bochs") || seq(f, "i915") || seq(f, "nouveau") ||
           seq(f, "virtio_gpu") || seq(f, "display");
}
bool is_storage_family(const char* f)
{
    return seq(f, "nvme") || seq(f, "ahci") || seq(f, "virtio_blk") || seq(f, "usb_storage") ||
           seq(f, "storage");
}
bool is_wifi_family(const char* f)
{
    return seq(f, "iwlwifi") || seq(f, "mt7921e") || seq(f, "mt7925") || seq(f, "ath11k") ||
           seq(f, "ath12k") || seq(f, "rtw89") || seq(f, "hwsim");
}
bool is_sound_family(const char* f)
{
    return seq(f, "sndhda") || seq(f, "sndusb") || seq(f, "sof") || seq(f, "hda") ||
           seq(f, "usb-audio") || seq(f, "audio");
}

struct Row {
    char plain[24];
    char family[24];
    char kind[8];        // kld / native
    char device[48];
    uint32_t bdf;
    uint16_t vendor, dev_id;
    char state[24];
    uint64_t since_ms;
    uint32_t starts;
    char reason[128];
    int restart;         // 0 kld, 1 ktools name, 2 hda, 3 usb-audio, 4 nvme refused, 5 display
    char kname[16];
    bool restartable;
};

Row g_rows[80], g_build[80];
int g_row_count;
volatile int g_fill_busy;

const char* state_word_kld(const KldAuto::FamilyStatus& st)
{
    if (st.running) return "running";
    if (st.hanging) return "hanging";
    if (st.gave_up) return "gave up";
    if (st.off) return "off";
    if (st.no_device) return "no such device";
    if (st.never_started) return "never started";
    if (st.stopped) return "off";
    return "off";
}
const char* state_word_native(const char* state)
{
    if (seq(state, "running") || seq(state, "active")) return "running";
    if (seq(state, "stopped")) return "off";
    if (seq(state, "absent")) return "no such device";
    return state;
}
void fmt_device(char* out, int cap, uint32_t bdf, uint16_t ven, uint16_t dev)
{
    if (!cap) return;
    if (bdf == 0xffffffffu) { int k = 0; const char* s = "-"; while (*s && k < cap - 1) out[k++] = *s++; out[k] = 0; return; }
    int p = 0;
    char b[8];
    auto putx = [&](unsigned v, int digits) {
        const char* h = "0123456789abcdef";
        for (int i = digits - 1; i >= 0; i--) b[digits - 1 - i] = h[(v >> (i * 4)) & 15];
        b[digits] = 0;
    };
    putx((bdf >> 16) & 0xFF, 2); p = app(out, p, cap, b); p = app(out, p, cap, ":");
    putx((bdf >> 8) & 0x1F, 2); p = app(out, p, cap, b); p = app(out, p, cap, ".");
    putx(bdf & 7, 1); p = app(out, p, cap, b);
    if (ven || dev) {
        p = app(out, p, cap, " ");
        putx(ven, 4); p = app(out, p, cap, b); p = app(out, p, cap, ":");
        putx(dev, 4); p = app(out, p, cap, b);
    }
    out[p < cap ? p : cap - 1] = 0;
}

void build_rows()
{
    while (__atomic_exchange_n(&g_fill_busy, 1, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(1);
    int n = 0;
    int fc = KldAuto::FamilyCount();
    for (int i = 0; i < fc && n < (int)(sizeof(g_build) / sizeof(g_build[0])); i++) {
        const char* fam = KldAuto::FamilyNameAt(i);
        if (!fam) continue;
        KldAuto::FamilyStatus st;
        if (!KldAuto::FamilyStatusByName(fam, &st)) continue;
        Row& r = g_build[n++];
        for (unsigned k = 0; k < sizeof(r); k++) ((uint8_t*)&r)[k] = 0;
        int p = 0;
        p = app(r.plain, p, sizeof(r.plain), plain_for_family(fam)); (void)p;
        p = app(r.family, 0, sizeof(r.family), fam); (void)p;
        app(r.kind, 0, sizeof(r.kind), "kld");
        if (st.has_device) fmt_device(r.device, sizeof(r.device), st.bdf, st.vendor, st.device);
        else app(r.device, 0, sizeof(r.device), st.platform ? "platform" : "-");
        r.bdf = st.has_device ? st.bdf : 0xffffffffu;
        r.vendor = st.vendor; r.dev_id = st.device;
        app(r.state, 0, sizeof(r.state), state_word_kld(st));
        r.since_ms = st.since_ms;
        r.starts = st.starts;
        app(r.reason, 0, sizeof(r.reason), st.reason);
        r.restart = 0;
        r.restartable = true;
    }
    // native rows: usb hid, hda, usb audio, nvme, network, display.
    struct NT { const char* key; const char* plain; const char* family; int kind; };
    static const NT nt[] = {
        { "usb-hid", "usb-mouse", "usb-hid", 1 },
        { "hda",     "sound",     "hda",     2 },
        { "usb-audio", "sound",   "usb-audio", 3 },
        { "nvme",    "storage",   "nvme",    4 },
        { "nic",     "network",   "nic",     1 },
        { "display", "graphics",  "display", 5 },
    };
    for (unsigned i = 0; i < sizeof(nt) / sizeof(nt[0]) && n < (int)(sizeof(g_build) / sizeof(g_build[0])); i++) {
        Row& r = g_build[n];
        for (unsigned k = 0; k < sizeof(r); k++) ((uint8_t*)&r)[k] = 0;
        app(r.plain, 0, sizeof(r.plain), nt[i].plain);
        app(r.family, 0, sizeof(r.family), nt[i].family);
        app(r.kind, 0, sizeof(r.kind), "native");
        app(r.kname, 0, sizeof(r.kname), nt[i].key);
        r.bdf = 0xffffffffu;
        r.restart = nt[i].kind;
        if (seq(nt[i].key, "hda")) {
            if (HDAudio::IsDetected()) {
                app(r.state, 0, sizeof(r.state), "running");
                app(r.device, 0, sizeof(r.device), "intel hda");
                app(r.reason, 0, sizeof(r.reason), "intel hd audio controller");
                r.starts = 1; r.restartable = true;
            } else {
                app(r.state, 0, sizeof(r.state), "no such device");
                app(r.device, 0, sizeof(r.device), "-");
                app(r.reason, 0, sizeof(r.reason), "no intel hd audio controller");
                r.restartable = false;
            }
        } else if (seq(nt[i].key, "usb-audio")) {
            if (UsbAudio::Present()) {
                app(r.state, 0, sizeof(r.state), "running");
                app(r.device, 0, sizeof(r.device), "usb audio");
                app(r.reason, 0, sizeof(r.reason), "usb audio device present");
                r.starts = 1; r.restartable = true;
            } else {
                app(r.state, 0, sizeof(r.state), "no such device");
                app(r.device, 0, sizeof(r.device), "-");
                app(r.reason, 0, sizeof(r.reason), "no usb audio device");
                r.restartable = false;
            }
        } else if (seq(nt[i].key, "nvme")) {
            if (NVMe::IsDetected()) {
                app(r.state, 0, sizeof(r.state), "running");
                app(r.device, 0, sizeof(r.device), "nvme");
                app(r.reason, 0, sizeof(r.reason), "Kurono runs from this disk; its driver is not restarted");
                r.starts = 1;
            } else {
                app(r.state, 0, sizeof(r.state), "no such device");
                app(r.device, 0, sizeof(r.device), "-");
                app(r.reason, 0, sizeof(r.reason), "no nvme controller");
            }
            r.restartable = false;
        } else {
            KTools::NativeRow nr;
            bool got = false;
            int nc = KTools::NativeCount();
            for (int k = 0; k < nc; k++) {
                if (!KTools::NativeAt(k, &nr)) continue;
                if (seq(nr.name, nt[i].key)) { got = true; break; }
            }
            if (!got) {
                app(r.state, 0, sizeof(r.state), "no such device");
                r.restartable = false;
                continue;
            }
            const char* st = state_word_native(nr.state);
            app(r.state, 0, sizeof(r.state), st);
            app(r.device, 0, sizeof(r.device), nr.detail);
            if (seq(nt[i].key, "usb-hid")) {
                int uc = USB::GetDeviceCount();
                for (int k = 0; k < uc; k++) {
                    const USBDeviceInfo* ud = USB::GetDevice(k);
                    if (!ud || !ud->connected) continue;
                    r.vendor = ud->vendor_id; r.dev_id = ud->product_id;
                    break;
                }
            }
            if (nr.why_not && nr.why_not[0]) app(r.reason, 0, sizeof(r.reason), nr.why_not);
            else if (seq(st, "running")) app(r.reason, 0, sizeof(r.reason), nr.detail);
            else app(r.reason, 0, sizeof(r.reason), nr.detail[0] ? nr.detail : st);
            r.starts = seq(st, "running") ? 1 : 0;
            r.restartable = nr.restartable && !is_storage_family(r.family) && !is_graphics_family(r.family);
        }
        n++;
    }
    // a restart may be reading the old rows: they are replaced only by finished ones
    for (int i = 0; i < n; i++) g_rows[i] = g_build[i];
    __atomic_store_n(&g_row_count, n, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fill_busy, 0, __ATOMIC_RELEASE);
}

int row_count()
{
    if (__atomic_load_n(&g_row_count, __ATOMIC_ACQUIRE) == 0) build_rows();
    return __atomic_load_n(&g_row_count, __ATOMIC_ACQUIRE);
}

int row_score(const Row& r)
{
    if (seq(r.state, "running")) return 100;
    if (seq(r.state, "hanging")) return 90;
    if (seq(r.state, "gave up")) return 80;
    if (seq(r.state, "never started")) return 60;
    if (seq(r.state, "off")) return 40;
    if (seq(r.state, "no such device")) return 0;
    return 20;
}

int resolve_name(const char* name, int* out, int max)
{
    if (!name || !*name) return 0;
    int n = row_count();
    int hits = 0;
    // exact family / native name / plain name.
    for (int i = 0; i < n; i++) {
        Row& r = g_rows[i];
        if (seq(r.family, name) || seq(r.kname, name)) {
            if (hits < max) out[hits] = i;
            hits++;
        }
    }
    if (hits) return hits;
    for (int i = 0; i < n; i++) {
        Row& r = g_rows[i];
        if (seq(r.plain, name)) {
            // "touchpad" is only i2chid; other plain names have several families.
            if (seq(name, "touchpad") && !seq(r.family, "i2chid")) continue;
            if (hits < max) out[hits] = i;
            hits++;
        }
    }
    if (hits) return hits;
    // pcibus:dev.fn or vvvv:dddd.
    if (contains_ci(name, ".") && contains_ci(name, ":")) {
        unsigned b = 0, d = 0, f = 0;
        const char* p = name;
        auto hx = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int k = 0;
        while (hx(*p) >= 0 && k < 2) { b = (b << 4) | (unsigned)hx(*p++); k++; }
        if (*p == ':') p++; else return 0;
        k = 0;
        while (hx(*p) >= 0 && k < 2) { d = (d << 4) | (unsigned)hx(*p++); k++; }
        if (*p == '.') p++; else return 0;
        k = 0;
        while (hx(*p) >= 0 && k < 1) { f = (f << 4) | (unsigned)hx(*p++); k++; }
        if (*p || !k) return 0;
        uint32_t bdf = (b << 16) | (d << 8) | f;
        for (int i = 0; i < n && hits < max; i++)
            if (g_rows[i].bdf == bdf) out[hits++] = i;
        return hits;
    }
    {
        const char* c = nullptr;
        for (const char* q = name; *q; q++) if (*q == ':') { c = q; break; }
        if (c && c != name) {
            auto parse4 = [](const char* s, unsigned* v) {
                unsigned r = 0;
                for (int i = 0; i < 4; i++) {
                    char ch = s[i];
                    int h = (ch >= '0' && ch <= '9') ? ch - '0'
                          : (ch >= 'a' && ch <= 'f') ? ch - 'a' + 10
                          : (ch >= 'A' && ch <= 'F') ? ch - 'A' + 10 : -1;
                    if (h < 0) return false;
                    r = (r << 4) | (unsigned)h;
                }
                *v = r;
                return true;
            };
            unsigned v = 0, d = 0;
            int vlen = (int)(c - name);
            if (vlen != 4 || slen(c + 1) != 4) return 0;
            if (!parse4(name, &v) || !parse4(c + 1, &d)) return 0;
            for (int i = 0; i < n && hits < max; i++)
                if (g_rows[i].vendor == (uint16_t)v && g_rows[i].dev_id == (uint16_t)d) out[hits++] = i;
            return hits;
        }
    }
    // usb id: usb:vvvv:pppp matches a native usb row's vendor/product (or its row when
    // the device cannot be named).
    if (starts(name, "usb:")) {
        const char* p = name + 4;
        auto hx = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        unsigned v = 0, d = 0;
        int k = 0;
        while (hx(*p) >= 0 && k < 4) { v = (v << 4) | (unsigned)hx(*p++); k++; }
        if (k == 4 && *p == ':') {
            p++; k = 0;
            while (hx(*p) >= 0 && k < 4) { d = (d << 4) | (unsigned)hx(*p++); k++; }
            if (k == 4 && !*p) {
                for (int i = 0; i < n && hits < max; i++)
                    if ((seq(g_rows[i].plain, "usb-mouse") || seq(g_rows[i].family, "usb-audio")) &&
                        g_rows[i].vendor == (uint16_t)v && g_rows[i].dev_id == (uint16_t)d)
                        out[hits++] = i;
                return hits;
            }
        }
        for (int i = 0; i < n && hits < max; i++)
            if (seq(g_rows[i].plain, "usb-mouse") || seq(g_rows[i].family, "usb-audio")) out[hits++] = i;
        return hits;
    }
    return 0;
}

void log_line(const char* what)
{
    SerialLogger::Log("[kdriver] ");
    SerialLogger::Log(what);
    SerialLogger::Log("\r\n");
}

void put_reason(char* out, int mx, const char* r)
{
    int p = slen(out);
    app(out, p, mx, r);
}

// check that the restarted device answers, as the task asks: a report or
// interrupt for input, link or scan for wi-fi, stream clock for sound.
bool check_answer(const Row& r, uint32_t wait_ms, char* msg, int mcap, uint32_t touch_r0, uint32_t touch_m0)
{
    if (msg && mcap > 0) msg[0] = 0;
    const char* f = r.family;
    uint64_t t0 = Timer::GetRealMs64();
    uint32_t limit = wait_ms < 2500 ? wait_ms : 2500;
    if (is_wifi_family(f)) limit = wait_ms < 10000 ? wait_ms : 10000;   // firmware first
    if (limit < 500) limit = 500;
    if (seq(f, "i2chid")) {
        for (;;) {
            uint32_t rr = 0, mm = 0;
            KldTouch::Counts(&rr, &mm);
            if (rr != touch_r0 || mm != touch_m0) return true;
            if (Timer::GetRealMs64() - t0 >= limit) break;
            Scheduler::SleepMs(20);
        }
        app(msg, 0, mcap, "running, but the touchpad has not answered yet: touch it");
        return false;
    }
    if (is_wifi_family(f)) {
        for (;;) {
            // the scan list and the state file are still there from before the restart
            if (KldNet::Attached()) return true;
            if (Timer::GetRealMs64() - t0 >= limit) break;
            Scheduler::SleepMs(50);
        }
        app(msg, 0, mcap, "running, but the wi-fi card has not answered yet");
        return false;
    }
    if (is_sound_family(f)) {
        for (;;) {
            if ((seq(f, "sndhda") || seq(f, "sndusb") || seq(f, "sof")) ? KldAudio::Attached()
                : AudioServer::GetStatus().backend_ready) {
                return true;
            }
            if (Timer::GetRealMs64() - t0 >= limit) break;
            Scheduler::SleepMs(50);
        }
        app(msg, 0, mcap, "running, but sound has not answered yet: no PCM stream");
        return false;
    }
    if (seq(f, "nic") || seq(f, "network")) {
        for (;;) {
            if (E1000::IsDetected() && (E1000::IsLinkUp() || KldNet::LinkUp() || KldNet::Attached())) return true;
            if (Timer::GetRealMs64() - t0 >= limit) break;
            Scheduler::SleepMs(50);
        }
        app(msg, 0, mcap, "running, but the network link has not answered yet");
        return false;
    }
    if (seq(f, "usb-hid") || seq(f, "usb-mouse")) {
        if (USB::IsDetected() && USB::IsHIDInputEnabled()) return true;
        app(msg, 0, mcap, "running, but usb input has not answered yet");
        return false;
    }
    if (seq(f, "hda") || seq(f, "usb-audio")) {
        if (AudioServer::GetStatus().backend_ready) return true;
        app(msg, 0, mcap, "running, but sound has not answered yet: no PCM stream");
        return false;
    }
    return true;
}

int do_restart(const Row r, bool force, uint32_t wait_ms, char* out, int mx, bool* log_once)
{
    (void)log_once;
    char msg[160];
    if (is_storage_family(r.family)) {
        char b[320]; int p = 0;
        p = app(b, p, sizeof(b), "kos driver: REFUSED: '");
        p = app(b, p, sizeof(b), r.family);
        p = app(b, p, sizeof(b), "' is a storage driver: the disk Kurono runs from is not restarted here");
        int pp = slen(out); app(out, pp, mx, b);
        return 3;
    }
    if (is_graphics_family(r.family)) {
        const bool sole = Outputs::Connected() <= 1;
        const bool drives_screen = seq(r.family, "display") ||
            (KldDisplay::Wanted() && KldDisplay::GetMode() != KldDisplay::MODE_OFF &&
             seq(r.state, "running"));
        if (sole && drives_screen) {
            char b[320]; int p = 0;
            p = app(b, p, sizeof(b), "kos driver: REFUSED: restarting '");
            p = app(b, p, sizeof(b), r.family);
            p = app(b, p, sizeof(b), "' would go dark for good: it draws the only screen");
            int pp = slen(out); app(out, pp, mx, b);
            return 3;
        }
        put_reason(out, mx, "kos driver: warning: the screen may go dark or flicker while the graphics driver restarts\n");
    }
    uint32_t tr0 = 0, tm0 = 0;
    KldTouch::Counts(&tr0, &tm0);
    bool ok = false;
    if (r.restart == 0) {
        // taking a device away from a native driver still asks, as before.
        KldAuto::FamilyStatus st;
        if (KldAuto::FamilyStatusByName(r.family, &st) && !st.has_job && st.native_owned && st.has_device) {
            char det[160]; int p = 0;
            const char* a = "give the "; p = app(det, p, sizeof(det), a);
            p = app(det, p, sizeof(det), r.family);
            p = app(det, p, sizeof(det), " driver a device its native driver has now");
            if (!AdminGate::Authorize("take a device from another driver", det)) {
                put_reason(out, mx, "kos driver: REFUSED: taking the device from its native driver needs approval\n");
                return 3;
            }
        }
        char why[160];
        int rc = KldAuto::RestartFamily(r.family, force, wait_ms, why, (int)sizeof(why));
        if (rc != 0) {
            char b[320]; int p = 0;
            p = app(b, p, sizeof(b), "kos driver: restart ");
            p = app(b, p, sizeof(b), r.family);
            p = app(b, p, sizeof(b), " failed: ");
            p = app(b, p, sizeof(b), why[0] ? why : "the driver did not come back");
            p = app(b, p, sizeof(b), "\n");
            SerialLogger::Log("[kdriver] restart ");
            SerialLogger::Log(r.family);
            SerialLogger::Log(" failed: ");
            SerialLogger::Log(why[0] ? why : "no answer");
            SerialLogger::Log("\r\n");
            int pp = slen(out); app(out, pp, mx, b);
            return rc == -4 ? 4 : (rc == -3 || rc == -5 ? 3 : 1);
        }
        ok = true;
        log_line("restart ok");
        SerialLogger::Log("  family="); SerialLogger::Log(r.family);
        SerialLogger::Log(" force="); SerialLogger::Log(force ? "1" : "0");
        SerialLogger::Log("\r\n");
    } else if (r.restart == 4) {
        put_reason(out, mx, "kos driver: REFUSED: the disk Kurono runs from is not restarted\n");
        return 3;
    } else if (r.restart == 5) {
        put_reason(out, mx, "kos driver: REFUSED: the native display driver has no clean stop and start\n");
        return 3;
    } else {
        char why[160]; why[0] = 0;
        if (r.restart == 2) ok = HDAudio::Restart();
        else if (r.restart == 3) ok = UsbAudio::Restart();
        else ok = KTools::NativeRestart(r.kname, why, (int)sizeof(why));
        if (!ok) {
            char b[320]; int p = 0;
            p = app(b, p, sizeof(b), "kos driver: restart ");
            p = app(b, p, sizeof(b), r.kname);
            p = app(b, p, sizeof(b), " failed: ");
            p = app(b, p, sizeof(b), why[0] ? why : "the driver refused or did not come back");
            p = app(b, p, sizeof(b), "\n");
            int pp = slen(out); app(out, pp, mx, b);
            return 1;
        }
        log_line("native restart ok");
        SerialLogger::Log("  name="); SerialLogger::Log(r.kname); SerialLogger::Log("\r\n");
    }
    char ans[160];
    bool answered = check_answer(r, wait_ms, ans, (int)sizeof(ans), tr0, tm0);
    char b[400]; int p = 0;
    p = app(b, p, sizeof(b), "kos driver: ");
    p = app(b, p, sizeof(b), r.plain);
    p = app(b, p, sizeof(b), " (");
    p = app(b, p, sizeof(b), r.family);
    p = app(b, p, sizeof(b), ") ");
    if (r.restart == 0) p = app(b, p, sizeof(b), "restarted");
    else p = app(b, p, sizeof(b), "restarted");
    if (answered) {
        p = app(b, p, sizeof(b), ": running and answering");
        if (is_sound_family(r.family)) {
            p = app(b, p, sizeof(b), " (sound stream attached)");
        } else if (is_wifi_family(r.family)) {
            p = app(b, p, sizeof(b), " (network device attached)");
        } else if (seq(r.family, "i2chid")) {
            p = app(b, p, sizeof(b), " (touchpad reports)");
        }
        p = app(b, p, sizeof(b), "\n");
    } else {
        p = app(b, p, sizeof(b), ": ");
        p = app(b, p, sizeof(b), ans[0] ? ans : "running, but the device has not answered yet");
        p = app(b, p, sizeof(b), "\n");
    }
    int pp = slen(out); app(out, pp, mx, b);
    return 0;
}

void json_escape(char* out, int p, int mx, const char* s)
{
    p = app(out, p, mx, "\"");
    for (; s && *s; s++) {
        char c = *s;
        if (c == '"' || c == '\\') { p = app(out, p, mx, "\\"); p = app(out, p, mx, c == '"' ? "\"" : "\\"); }
        else if (c == '\n' || c == '\r' || c == '\t') p = app(out, p, mx, " ");
        else { char t[2] = { c, 0 }; p = app(out, p, mx, t); }
    }
    app(out, p, mx, "\"");
}

int list_cmd(bool json, char* out, int mx)
{
    build_rows();
    int n = __atomic_load_n(&g_row_count, __ATOMIC_ACQUIRE);
    int p = 0;
    if (json) {
        p = app(out, p, mx, "[");
        for (int i = 0; i < n; i++) {
            const Row& r = g_rows[i];
            if (i) p = app(out, p, mx, ",");
            p = app(out, p, mx, "{\"plain\":");
            json_escape(out, p, mx, r.plain);
            p = slen(out);
            p = app(out, p, mx, ",\"family\":");
            json_escape(out, p, mx, r.family);
            p = slen(out);
            p = app(out, p, mx, ",\"kind\":");
            json_escape(out, p, mx, r.kind);
            p = slen(out);
            p = app(out, p, mx, ",\"device\":");
            json_escape(out, p, mx, r.device);
            p = slen(out);
            p = app(out, p, mx, ",\"state\":");
            json_escape(out, p, mx, r.state);
            p = slen(out);
            p = app(out, p, mx, ",\"since_ms\":");
            p = appn(out, p, mx, (long long)r.since_ms);
            p = app(out, p, mx, ",\"starts\":");
            p = appn(out, p, mx, (long long)r.starts);
            p = app(out, p, mx, ",\"reason\":");
            json_escape(out, p, mx, r.reason);
            p = slen(out);
            p = app(out, p, mx, "}");
        }
        p = app(out, p, mx, "]\n");
        return 0;
    }
    p = app(out, p, mx, "PLAIN        FAMILY       DEVICE                   STATE          SINCE   STARTS  LAST REASON\n");
    uint64_t now = Timer::GetRealMs64();
    for (int i = 0; i < n; i++) {
        const Row& r = g_rows[i];
        p = apppad(out, p, mx, r.plain, 13);
        p = apppad(out, p, mx, r.family, 13);
        p = apppad(out, p, mx, r.device, 25);
        p = apppad(out, p, mx, r.state, 15);
        char since[24]; int sp = 0;
        if (r.since_ms && now >= r.since_ms) {
            sp = appn(since, sp, sizeof(since), (long long)((now - r.since_ms) / 1000));
            sp = app(since, sp, sizeof(since), "s");
        } else {
            sp = app(since, sp, sizeof(since), "-");
        }
        p = apppad(out, p, mx, since, 8);
        p = appn(out, p, mx, r.starts);
        p = apppad(out, p, mx, "", 8);
        p = app(out, p, mx, r.reason);
        p = app(out, p, mx, "\n");
    }
    return 0;
}

int log_cmd(const char* name, char* out, int mx)
{
    int idx[8];
    int hits = resolve_name(name, idx, 8);
    if (!hits) {
        int p = 0;
        p = app(out, p, mx, "kos driver: no such driver '");
        p = app(out, p, mx, name ? name : "");
        p = app(out, p, mx, "' (kos driver list)\n");
        return 2;
    }
    const Row& r = g_rows[idx[0]];
    const char* terms[8]; int nt = 0;
    terms[nt++] = r.family;
    if (!seq(r.plain, r.family)) terms[nt++] = r.plain;
    if (seq(r.family, "nic")) { terms[nt++] = "e1000"; terms[nt++] = "eth0"; terms[nt++] = "Network"; }
    if (seq(r.family, "nvme") || seq(r.family, "storage")) terms[nt++] = "NVMe";
    if (seq(r.family, "hda")) terms[nt++] = "hda";
    if (seq(r.family, "usb-hid") || seq(r.family, "usb-mouse")) terms[nt++] = "USB";
    if (seq(r.family, "display")) terms[nt++] = "display";
    const char* path = "/kurono/var/log/serial.log";
    int sz = KVFS::GetFileSize(path);
    if (sz <= 0) {
        int p = 0;
        p = app(out, p, mx, "kos driver log: the serial log is empty or missing\n");
        return 1;
    }
    const uint32_t BUF = 262144;
    uint32_t want = BUF - 1;
    char* buf = (char*)KernelHeap::Alloc(want + 1);
    if (!buf) { int p = 0; p = app(out, p, mx, "kos driver log: not enough memory\n"); return 1; }
    uint32_t off = (uint32_t)sz > want ? (uint32_t)sz - want : 0;
    int got = KVFS::ReadFileAt(path, off, buf, want);
    if (got <= 0) { KernelHeap::Free(buf); int p = 0; p = app(out, p, mx, "kos driver log: read failed\n"); return 1; }
    buf[got] = 0;
    const int lines = 30;
    int start = got, found = 0;
    for (int i = got - 1; i >= 0 && found < lines; i--) {
        if (i == 0 || buf[i - 1] == '\n') {
            int e = i; while (e < got && buf[e] != '\n') e++;
            char keep = buf[e]; buf[e] = 0;
            bool m = false;
            for (int k = 0; k < nt && !m; k++) if (contains_ci(buf + i, terms[k])) m = true;
            buf[e] = keep;
            if (m) { found++; start = i; }
        }
    }
    int p = 0;
    p = app(out, p, mx, "== driver log: ");
    p = app(out, p, mx, r.plain);
    p = app(out, p, mx, " (");
    p = app(out, p, mx, r.family);
    p = app(out, p, mx, "), last ");
    p = appn(out, p, mx, found);
    p = app(out, p, mx, " lines ==\n");
    int written = 0;
    for (int i = start; i < got && written < lines; ) {
        int e = i; while (e < got && buf[e] != '\n') e++;
        char keep = buf[e]; buf[e] = 0;
        bool m = false;
        for (int k = 0; k < nt && !m; k++) if (contains_ci(buf + i, terms[k])) m = true;
        if (m) {
            for (char* q = buf + i; *q; q++) if (*q != '\r') { if (p < mx - 1) out[p++] = *q; }
            if (p < mx - 1) out[p++] = '\n';
            written++;
        }
        buf[e] = keep;
        i = e + 1;
    }
    out[p] = 0;
    KernelHeap::Free(buf);
    return 0;
}

volatile int g_async_busy = 0;
char g_async_name[32];
bool g_async_force = false;
volatile int g_last_status = -1;
char g_last_msg[256];
char g_last_name[32];

[[noreturn]] void async_entry()
{
    char name[32]; int k = 0;
    while (g_async_name[k] && k < 31) { name[k] = g_async_name[k]; k++; }
    name[k] = 0;
    bool force = g_async_force;
    char out[512]; out[0] = 0;
    int idx[8];
    int hits = resolve_name(name, idx, 8);
    int st = 2;
    if (!hits) {
        int p = 0;
        p = app(out, p, sizeof(out), "no such driver '"); p = app(out, p, sizeof(out), name);
        p = app(out, p, sizeof(out), "'");
    } else if (hits > 1) {
        int best = idx[0], bs = row_score(g_rows[idx[0]]);
        for (int q = 1; q < hits; q++) { int sc = row_score(g_rows[idx[q]]); if (sc > bs) { bs = sc; best = idx[q]; } }
        st = do_restart(g_rows[best], force, 20000, out, (int)sizeof(out), nullptr);
    } else {
        st = do_restart(g_rows[idx[0]], force, 20000, out, (int)sizeof(out), nullptr);
    }
    g_last_status = st;
    k = 0; while (out[k] && k < (int)sizeof(g_last_msg) - 1) { g_last_msg[k] = out[k]; k++; }
    g_last_msg[k] = 0;
    k = 0; while (name[k] && k < (int)sizeof(g_last_name) - 1) { g_last_name[k] = name[k]; k++; }
    g_last_name[k] = 0;
    __atomic_store_n(&g_async_busy, 0, __ATOMIC_RELEASE);
    Scheduler::Exit();
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace

void LogLine(const char* what) { log_line(what); }

bool RequestRestart(const char* name, bool force)
{
    if (!name || !name[0]) return false;
    int z = 0;
    if (!__atomic_compare_exchange_n(&g_async_busy, &z, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
    int k = 0; while (name[k] && k < (int)sizeof(g_async_name) - 1) { g_async_name[k] = name[k]; k++; }
    g_async_name[k] = 0;
    g_async_force = force;
    Scheduler::SpawnKernelProcess("kdriver-restart", async_entry, PRIO_NORMAL, 64, 32 * 1024);
    return true;
}
bool Busy() { return __atomic_load_n(&g_async_busy, __ATOMIC_ACQUIRE) != 0; }
void LastResult(int* status, char* msg, int cap, char* name, int ncap)
{
    if (status) *status = g_last_status;
    if (msg && cap > 0) { int k = 0; while (g_last_msg[k] && k < cap - 1) { msg[k] = g_last_msg[k]; k++; } msg[k] = 0; }
    if (name && ncap > 0) { int k = 0; while (g_last_name[k] && k < ncap - 1) { name[k] = g_last_name[k]; k++; } name[k] = 0; }
}

int InfoCount()
{
    build_rows();
    return __atomic_load_n(&g_row_count, __ATOMIC_ACQUIRE);
}

bool InfoAt(int i, char* plain, int pcap, char* family, int fcap, char* device, int dcap,
            char* state, int scap, char* reason, int rcap, bool* restartable)
{
    // the rows InfoCount built: a fresh table for every row was 80 times the work
    int n = __atomic_load_n(&g_row_count, __ATOMIC_ACQUIRE);
    if (i < 0 || i >= n) return false;
    const Row& r = g_rows[i];
    if (plain && pcap > 0) { int q = 0; while (r.plain[q] && q < pcap - 1) { plain[q] = r.plain[q]; q++; } plain[q] = 0; }
    if (family && fcap > 0) { int q = 0; while (r.family[q] && q < fcap - 1) { family[q] = r.family[q]; q++; } family[q] = 0; }
    if (device && dcap > 0) { int q = 0; while (r.device[q] && q < dcap - 1) { device[q] = r.device[q]; q++; } device[q] = 0; }
    if (state && scap > 0) { int q = 0; while (r.state[q] && q < scap - 1) { state[q] = r.state[q]; q++; } state[q] = 0; }
    if (reason && rcap > 0) { int q = 0; while (r.reason[q] && q < rcap - 1) { reason[q] = r.reason[q]; q++; } reason[q] = 0; }
    if (restartable) *restartable = r.restartable ||
        (r.restart == 1) || r.restart == 2 || r.restart == 3;
    return true;
}

bool RestartByIndex(int i, bool force, char* out, int mx, int* status)
{
    build_rows();
    int n = __atomic_load_n(&g_row_count, __ATOMIC_ACQUIRE);
    if (i < 0 || i >= n) { if (status) *status = 2; return false; }
    bool lo = false;
    int st = do_restart(g_rows[i], force, 20000, out, mx, &lo);
    if (status) *status = st;
    return st == 0;
}

int Command(int argc, const char** argv, char* out, int mx)
{
    if (mx > 0) out[0] = 0;
    const char* sub = argc >= 3 ? argv[2] : "";
    if (!sub[0] || seq(sub, "list") || seq(sub, "ls")) {
        bool json = false;
        for (int a = 3; a < argc; a++) if (seq(argv[a], "--json")) json = true;
        return list_cmd(json, out, mx);
    }
    if (seq(sub, "stats")) {
        KldBroker::PoolStats ps; KldBroker::GetPoolStats(&ps);
        int p = 0;
        p = app(out, p, mx, "broker: containers="); p = appn(out, p, mx, ps.cont_used);
        p = app(out, p, mx, " grants="); p = appn(out, p, mx, ps.grant_used);
        p = app(out, p, mx, " vectors="); p = appn(out, p, mx, ps.vec_used);
        p = app(out, p, mx, " aliases="); p = appn(out, p, mx, ps.alias_used);
        p = app(out, p, mx, "\nframes: free="); p = appn(out, p, mx, (long long)PMM::GetFreeFrames());
        p = app(out, p, mx, " used="); p = appn(out, p, mx, (long long)PMM::GetUsedFrames());
        p = app(out, p, mx, " total="); p = appn(out, p, mx, (long long)(PMM::GetTotalMemory() >> 12));
        p = app(out, p, mx, "\n");
        return 0;
    }
    if (seq(sub, "log")) {
        if (argc < 4) { int p = 0; p = app(out, p, mx, "usage: kos driver log NAME\n"); return 2; }
        return log_cmd(argv[3], out, mx);
    }
    if (seq(sub, "restart")) {
        const char* name = nullptr;
        bool force = false;
        uint32_t wait_ms = 20000;
        for (int a = 3; a < argc; a++) {
            if (seq(argv[a], "--force")) { force = true; continue; }
            if (seq(argv[a], "--wait") && a + 1 < argc) {
                int v = 0; bool ok = true;
                const char* q = argv[++a];
                if (!*q) ok = false;
                for (; *q; q++) { if (*q < '0' || *q > '9') { ok = false; break; } if (v < 1000) v = v * 10 + (*q - '0'); }
                if (ok && v > 0) wait_ms = (uint32_t)(v < 120 ? v : 120) * 1000u;
                continue;
            }
            if (!name) name = argv[a];
        }
        if (!name) {
            int p = 0;
            p = app(out, p, mx, "usage: kos driver restart NAME [--force] [--wait 20]\n");
            return 2;
        }
        int idx[8];
        int hits = resolve_name(name, idx, 8);
        if (!hits) {
            int p = 0;
            p = app(out, p, mx, "kos driver: no such driver '");
            p = app(out, p, mx, name);
            p = app(out, p, mx, "' (kos driver list)\n");
            return 2;
        }
        if (hits > 1) {
            // several families share a plain name: pick the one that is running or has a job/device.
            int best = -1, bs = -1, second = -1;
            for (int k = 0; k < hits; k++) {
                int sc = row_score(g_rows[idx[k]]);
                if (sc > bs) { second = best; best = idx[k]; bs = sc; }
                else if (sc > 0 && second < 0) second = idx[k];
            }
            if (bs <= 0) {
                int p = 0;
                p = app(out, p, mx, "kos driver: no device for '");
                p = app(out, p, mx, name);
                p = app(out, p, mx, "' (kos driver list)\n");
                return 4;
            }
            if (second >= 0 && row_score(g_rows[second]) == bs) {
                // two equally live drivers under one plain name: require the family.
                int p = 0;
                p = app(out, p, mx, "kos driver: '");
                p = app(out, p, mx, name);
                p = app(out, p, mx, "' matches several drivers; name one of: ");
                for (int k = 0; k < hits; k++) {
                    p = app(out, p, mx, g_rows[idx[k]].family);
                    if (k + 1 < hits) p = app(out, p, mx, ", ");
                }
                p = app(out, p, mx, "\n");
                return 2;
            }
            int res = do_restart(g_rows[best], force, wait_ms, out, mx, nullptr);
            return res;
        }
        return do_restart(g_rows[idx[0]], force, wait_ms, out, mx, nullptr);
    }
    int p = 0;
    p = app(out, p, mx,
        "usage: kos driver list [--json] | log NAME | restart NAME [--force] [--wait 20] | stats\n"
        "  NAME is a plain name (touchpad, wifi, bluetooth, sound, webcam, graphics, usb-mouse,\n"
        "  network), a family (i2chid, e1000, sndhda, ...) or a pci/usb id (8086:100e).\n");
    return 2;
}

}  // namespace KDriver
// end of file.
