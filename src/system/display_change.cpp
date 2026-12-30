// display_change: see the header. everything here runs on the gui thread.
#include "display_change.h"
#include "ui_config.h"
#include "backlight.h"
#include "../apps/system_settings.h"
#include "../apps/settings_display.h"
#include "../drivers/graphics.h"
#include "../drivers/display_mgr.h"
#include "../drivers/intel_modeset.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../ui/frame_pacer.h"
#include "../ui/modern_draw.h"
#include "../ui/font.h"
#include "../kui/kui_kernel.h"

namespace DisplayChange {

// the state before the change. screens by their framebuffer: the slots change places with the primary
struct Before { bool multi; int n, primary; uint64_t phys[OUTPUT_MAX]; bool on[OUTPUT_MAX]; int ax[OUTPUT_MAX], ay[OUTPUT_MAX]; int w, h, hz; };
static Before   g_was;
static bool     g_open;            // a change waits for "keep"
static uint32_t g_since;
static uint32_t g_ident;           // the numbers are shown since
static Answer   g_answer = NONE;
static int      g_seq;            // one more for every Request that was answered
int Seq(){ return g_seq; }

static bool str_eq(const char* a, const char* b){ while(*a && *a == *b){ a++; b++; } return *a == *b; }
static void app(char* d, const char* s, int cap){ int n = 0; while(d[n]) n++; while(*s && n < cap - 1) d[n++] = *s++; d[n] = 0; }
static void app_int(char* d, int v, int cap){
    char t[14]; int n = 0; unsigned u = v < 0 ? (unsigned)-v : (unsigned)v;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while(u);
    if(v < 0) t[n++] = '-';
    char r[14]; int k = 0; while(n) r[k++] = t[--n]; r[k] = 0;
    app(d, r, cap);
}
static bool can_switch(){
    DisplayBackend be = DisplayManager::GetBackend();
    return be == DISPLAY_BACKEND_BGA || be == DISPLAY_BACKEND_VIRTIO_GPU;
}
static bool overlap(int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh){
    return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
}

static void remember(Before& b){
    b.multi = Graphics::MultiActive();
    b.n = Outputs::Total(); b.primary = 0;
    for(int i = 0; i < OUTPUT_MAX; i++){
        const Output* o = Outputs::Get(i);
        b.phys[i] = o && i < b.n ? o->phys : 0;
        b.on[i] = o && i < b.n && o->connected; b.ax[i] = o ? o->ax : 0; b.ay[i] = o ? o->ay : 0;
    }
    b.w = (int)DisplayManager::GetWidth(); b.h = (int)DisplayManager::GetHeight();
    b.hz = (int)IntelModeset::CurrentHz();
}

// what comes over the socket is checked like what comes from the page: the primary is on and at 0,0, nothing is left
// of or above it, no two screens overlap unless all show the same
static bool sane(const Plan& p){
    const int n = Outputs::Total();
    if(p.primary < 0 || p.primary >= n || !p.on[p.primary] || p.ax[p.primary] || p.ay[p.primary]) return false;
    bool mirror = true; const Output* po = Outputs::Get(p.primary);
    for(int i = 0; i < n; i++) if(p.on[i] && (p.ax[i] || p.ay[i])) mirror = false;
    for(int i = 0; i < n; i++){
        if(!p.on[i]) continue;
        const Output* a = Outputs::Get(i);
        if(!a || p.ax[i] < 0 || p.ay[i] < 0 || p.ax[i] > 32768 || p.ay[i] > 32768) return false;
        if(mirror && (a->pw != po->pw || a->ph != po->ph)) return false;
        for(int j = i + 1; j < n && !mirror; j++){
            const Output* b = Outputs::Get(j);
            if(b && p.on[j] && overlap(p.ax[i], p.ay[i], a->pw, a->ph, p.ax[j], p.ay[j], b->pw, b->ph)) return false;
        }
    }
    return true;
}
static bool known_mode(int w, int h){
    static DisplayMode m[DISPLAY_MODE_COUNT]; int n = 0;
    if(!DisplayManager::GetSupportedModes(m, DISPLAY_MODE_COUNT, &n)) return false;
    for(int i = 0; i < n; i++) if((int)m[i].width == w && (int)m[i].height == h) return true;
    return false;
}

static bool set_rate(int hz){
    char msg[128];
    if(!IntelModeset::SetRate(msg, (int)sizeof(msg), (uint32_t)hz)) return false;
    FramePacer::OutputsChanged();
    return true;
}
static bool set_mode(int w, int h){
    if(DisplayManager::SetResolution((uint32_t)w, (uint32_t)h, 32)) return true;
    // the old mode stays; vram was cleared by the attempt, so repaint all
    Graphics::MarkDirty(0, 0, Graphics::GetWidth(), Graphics::GetHeight());
    Graphics::MarkUIDirty();
    return false;
}

void Undo();
bool Request(const Plan& p){
    Before was; remember(was);
    if(g_open) was = g_was;                    // a second change before the answer goes back to the same start
    const bool multi = Graphics::MultiActive();
    bool did = false, ok = true;
    if(p.hz > 0 && p.hz != (int)IntelModeset::CurrentHz()){
        uint64_t phys = 0; int w = 0, h = 0; uint32_t pitch = 0;
        ok = IntelModeset::GetOutput(&phys, &w, &h, &pitch) && set_rate(p.hz);
        did = ok;
    }
    if(ok && multi){
        if(!sane(p)) ok = false;
        else { Graphics::RequestOutputConfig(p.primary, p.on, p.ax, p.ay); did = true; }
    }
    if(ok && !multi && p.w > 0 && p.h > 0 && (p.w != (int)DisplayManager::GetWidth() || p.h != (int)DisplayManager::GetHeight())){
        ok = can_switch() && known_mode(p.w, p.h) && set_mode(p.w, p.h);
        did = did || ok;
    }
    g_answer = ok ? APPLIED : REFUSED;
    SerialLogger::Log(ok ? "[displays] changed, waiting for \"keep\"\r\n" : "[displays] the change was refused, nothing else was touched\r\n");
    if(did){ g_was = was; g_open = true; g_since = Timer::GetRealMs(); if(!ok) Undo(); }
    g_seq++;
    Graphics::MarkUIDirty();
    return ok;
}
Answer Result(){ return g_answer; }
void Settle(){ g_answer = NONE; }
int Left(){
    if(!g_open) return 0;
    uint32_t el = Timer::GetRealMs() - g_since;
    return el >= (uint32_t)KEEP_MS ? 1 : KEEP_MS - (int)el;
}

void Undo(){
    if(!g_open) return;
    g_open = false;
    if(g_was.multi && Graphics::MultiActive()){
        bool on[OUTPUT_MAX] = {}; int ax[OUTPUT_MAX] = {}, ay[OUTPUT_MAX] = {}, prim = 0;
        for(int k = 0; k < g_was.n; k++)
            for(int i = 0; i < Outputs::Total(); i++){
                const Output* o = Outputs::Get(i);
                if(!o || o->phys != g_was.phys[k]) continue;
                on[i] = g_was.on[k]; ax[i] = g_was.ax[k]; ay[i] = g_was.ay[k];
                if(k == 0) prim = i;
            }
        Graphics::RequestOutputConfig(prim, on, ax, ay);
    } else if(!g_was.multi && ((int)DisplayManager::GetWidth() != g_was.w || (int)DisplayManager::GetHeight() != g_was.h)) set_mode(g_was.w, g_was.h);
    if(g_was.hz > 0 && g_was.hz != (int)IntelModeset::CurrentHz()) set_rate(g_was.hz);
    Graphics::MarkUIDirty();
    SerialLogger::Log("[displays] went back to the setup before\r\n");
}

void Keep(){
    if(!g_open) return;
    g_open = false;
    const int hz = (int)IntelModeset::CurrentHz();
    if(hz > 0) UIConfig::SetInt("display.dp_hz", hz, true);
    if(Graphics::MultiActive()){
        const int n = Outputs::Total();
        UIConfig::SetInt("display.outputs", n, true);
        for(int k = 0; k < n; k++){           // slot order: the primary is first
            const Output* o = Outputs::Get(k);
            if(!o) continue;
            char key[20] = "display.out"; app_int(key, k, 20);
            char v[48]; v[0] = 0;
            app(v, o->name, 48);
            const int f[5] = { o->pw, o->ph, o->connected ? 1 : 0, o->ax, o->ay };
            for(int i = 0; i < 5; i++){ app(v, ",", 48); app_int(v, f[i], 48); }
            UIConfig::Set(key, v, true);
        }
    } else if(can_switch()){
        char v[24]; v[0] = 0;
        app_int(v, (int)DisplayManager::GetWidth(), 24); app(v, "x", 24); app_int(v, (int)DisplayManager::GetHeight(), 24);
        UIConfig::Set("display.mode", v, true);
    }
    UIConfig::Save();
    SerialLogger::Log("[displays] kept and saved\r\n");
}

bool Numbers(){ return g_ident != 0; }
void Identify(){ g_ident = Timer::GetRealMs(); if(!g_ident) g_ident = 1; Graphics::MarkUIDirty(); }

int Brightness(int slot){ int v = Graphics::GetOutputBrightness(slot); return v <= 0 ? 100 : (v < 10 ? 10 : (v > 100 ? 100 : v)); }
// the same steps as the control center: the compositor's dim, and the panel's own lamp behind output 0
void SetBrightness(int slot, int pct, bool save){
    if(slot < 0 || slot >= OUTPUT_MAX) return;
    if(pct < 10) pct = 10;
    if(pct > 100) pct = 100;
    if(Brightness(slot) != pct){
        Graphics::SetOutputBrightness(slot, pct);
        if(slot == 0){ DisplayManager::SetBrightness((uint8_t)(pct * 255 / 100)); Backlight::Set(pct); }
    }
    if(!save) return;
    char key[32] = "display.brightness";
    if(slot > 0){ app(key, ".", 32); app_int(key, slot, 32); }
    UIConfig::SetInt(key, pct, true);
    UIConfig::Save();
}

// once per frame
static int number_of(const char* name, int fallback){
    int n = 0, v = 0; while(name[n]) n++;
    int i = n; while(i > 0 && name[i - 1] >= '0' && name[i - 1] <= '9') i--;
    for(int k = i; k < n; k++) v = v * 10 + (name[k] - '0');
    return i < n ? v : fallback;
}
void Tick(){
    const uint32_t now = Timer::GetRealMs();
    if(g_open){
        if(now - g_since >= (uint32_t)KEEP_MS) Undo();
        else {
            Graphics::RequestFrameAt(g_since + (uint32_t)KEEP_MS + 5u);
            // the settings window built into the kernel is closed by a mode change: it holds the question
            if(!KuiKernel::Ring3Wanted("settings") && !SystemSettings::IsOpen()) SystemSettings::OpenPage("display");
        }
    }
    if(!g_ident) return;
    const uint32_t DUR = 2600, el = now - g_ident;
    const int total = Outputs::Multi() ? Outputs::Total() : 1;
    if(el >= DUR){ g_ident = 0; Graphics::MarkUIDirty(); return; }
    // it grows in and shrinks out: a half clear rounded box shows its corners twice
    float grow = 1.0f;
    if(el < 180){ const float u = 1.0f - (float)el / 180.0f; grow = 1.0f - u * u * u; }
    else if(el > DUR - 160){ const float u = 1.0f - (float)(DUR - el) / 160.0f; grow = 1.0f - u * u; }
    if(grow < 0.08f){ Graphics::MarkUIDirty(); return; }
    const int a = 255;
    for(int i = 0; i < total; i++){
        const Output* o = Outputs::Multi() ? Outputs::Get(i) : nullptr;
        if(Outputs::Multi() && (!o || !o->connected)) continue;
        const int ox = o ? o->x : 0, oy = o ? o->y : 0, ow = o ? o->w : Graphics::GetWidth(), oh = o ? o->h : Graphics::GetHeight();
        int dup = 0;                              // mirrored screens share a place: their numbers side by side
        for(int j = 0; j < i; j++){ const Output* p = Outputs::Get(j); if(o && p && p->connected && p->x == o->x && p->y == o->y) dup++; }
        int sz = oh / 4; if(sz < 120) sz = 120; if(sz > 260) sz = 260;
        const int full = sz; sz = (int)((float)full * grow);
        const int bx = ox + (ow - full) / 2 + dup * (full + 24) + (full - sz) / 2, by = oy + (oh - sz) / 2;
        const uint32_t bg = 0xFF14171A;
        MDraw::Shadow(bx, by, sz, sz, sz / 8, 18, 6, a / 2);
        MDraw::RoundRect(bx, by, sz, sz, sz / 8, bg, bg, a);
        char b[6]; b[0] = 0; app_int(b, o ? number_of(o->name, i + 1) : 1, 6);
        const float px = (float)sz * 0.62f;
        const uint32_t fg = 0x00FFFFFFu | ((uint32_t)a << 24);
        if(FontTTF::ok){ int tw = FontTTF::MeasureText(px, b, true); FontTTF::DrawText(bx + (sz - tw) / 2, by + (sz - (int)px) / 2 - (int)(px * 0.06f), px, b, fg, true); }
        else FontTTF::DrawPixel(bx + sz / 3, by + sz / 4, px, b, fg);
        Graphics::MarkDirty(bx - 24, by - 24, sz + 48, sz + 56);
    }
    Graphics::MarkUIDirty();
}

// at boot
static bool parse_entry(const char* v, char* name, int f[5]){
    int i = 0, n = 0;
    while(v[i] && v[i] != ',' && n < 15) name[n++] = v[i++];
    name[n] = 0;
    for(int k = 0; k < 5; k++){
        if(v[i] != ',') return false;
        i++;
        bool neg = v[i] == '-'; if(neg) i++;
        if(v[i] < '0' || v[i] > '9') return false;
        int x = 0;
        while(v[i] >= '0' && v[i] <= '9' && x < 1000000) x = x * 10 + (v[i++] - '0');
        f[k] = neg ? -x : x;
    }
    return true;
}
void RestoreModeAtBoot(){
    if(Graphics::MultiActive()) return;
    // the resolution that was kept, where kurono can set one at all
    const char* v = UIConfig::Str("display.mode", "");
    int w = 0, h = 0, i = 0;
    while(v[i] >= '0' && v[i] <= '9' && w < 100000) w = w * 10 + (v[i++] - '0');
    if(v[i] == 'x') i++;
    while(v[i] >= '0' && v[i] <= '9' && h < 100000) h = h * 10 + (v[i++] - '0');
    if(w <= 0 || h <= 0 || (w == (int)DisplayManager::GetWidth() && h == (int)DisplayManager::GetHeight())) return;
    const bool ok = can_switch() && known_mode(w, h) && set_mode(w, h);
    SerialLogger::Log(ok ? "[displays] restored the saved resolution\r\n" : "[displays] the saved resolution cannot be set here\r\n");
}
void RestoreAtBoot(){
    if(!Graphics::MultiActive()) return;       // one screen: RestoreModeAtBoot, once the mode setting is up
    const int total = Outputs::Total();
    if(UIConfig::Int("display.outputs", 0) != total) return;
    Plan p = {}; p.primary = -1;
    bool used[OUTPUT_MAX] = {};
    for(int k = 0; k < total; k++){
        char key[20] = "display.out"; app_int(key, k, 20);
        const char* v = UIConfig::Str(key, nullptr);
        char nm[16]; int f[5];
        if(!v || !parse_entry(v, nm, f)) return;
        int slot = -1;
        for(int i = 0; i < total; i++){
            const Output* o = Outputs::Get(i);
            if(!used[i] && o && o->pw == f[0] && o->ph == f[1] && str_eq(o->name, nm)){ slot = i; break; }
        }
        if(slot < 0){ SerialLogger::Log("[displays] saved arrangement is for other outputs, not restored\r\n"); return; }
        used[slot] = true;
        p.on[slot] = f[2] != 0; p.ax[slot] = f[3]; p.ay[slot] = f[4];
        if(k == 0) p.primary = slot;
    }
    if(p.primary < 0 || !sane(p)) return;
    Graphics::RequestOutputConfig(p.primary, p.on, p.ax, p.ay);
    Graphics::ApplyPendingOutputOp();
    int ox[OUTPUT_MAX], oy[OUTPUT_MAX], sa, sb;
    Graphics::TakeOutputReloc(ox, oy, &sa, &sb);   // no windows yet: drop it
    SerialLogger::Log("[displays] restored the saved arrangement\r\n");
}

}  // namespace DisplayChange

namespace DisplaySettings {
void RestoreAtBoot(){ DisplayChange::RestoreAtBoot(); }
void Overlay(){ DisplayChange::Tick(); }
}
// end of file.
