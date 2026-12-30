//  kurono os - settings module: keyboard
//  the layout, and every shortcut Kurono handles itself. the keyboard at the top shows the keys of the shortcut under
//  the pointer; a key pressed on it lists what it does.
#include "system_settings.h"
#include "settings_kit.h"
#include "../system/ui_config.h"
#include "../system/key_layouts.h"
#include "../system/shortcut_table.h"

using namespace SettingsUI;

namespace {

char s_query[48];
int  s_layout = 0;
int  s_show = 0;                 // the shortcut whose keys are lit
int  s_hot = -1;                 // the one under the pointer this frame

bool same(const char* a, const char* b){
    while(*a && *a == *b){ a++; b++; }
    return *a == *b;
}

// w in quarters of a key. name is what the shortcut table calls it, face what stands on it
struct Key { const char* name; const char* face; unsigned char w; };
const Key kR0[] = { {"Esc","Esc",4},{"",nullptr,2},{"F1","F1",4},{"F2","F2",4},{"F3","F3",4},{"F4","F4",4},{"",nullptr,2},{"F5","F5",4},{"F6","F6",4},{"F7","F7",4},{"F8","F8",4},{"",nullptr,2},{"F9","F9",4},{"F10","F10",4},{"F11","F11",4},{"F12","F12",4},{"",nullptr,2},{"Print Screen","PrtSc",6} };
const Key kR1[] = { {"`","`",4},{"1","1",4},{"2","2",4},{"3","3",4},{"4","4",4},{"5","5",4},{"6","6",4},{"7","7",4},{"8","8",4},{"9","9",4},{"0","0",4},{"-","-",4},{"+","=",4},{"Backspace","Back",8},{"",nullptr,2},{"Page Up","PgUp",4} };
const Key kR2[] = { {"Tab","Tab",6},{"Q","Q",4},{"W","W",4},{"E","E",4},{"R","R",4},{"T","T",4},{"Y","Y",4},{"U","U",4},{"I","I",4},{"O","O",4},{"P","P",4},{"[","[",4},{"]","]",4},{"\\","\\",6},{"",nullptr,2},{"Page Down","PgDn",4} };
const Key kR3[] = { {"Caps","Caps",7},{"A","A",4},{"S","S",4},{"D","D",4},{"F","F",4},{"G","G",4},{"H","H",4},{"J","J",4},{"K","K",4},{"L","L",4},{";",";",4},{"'","'",4},{"Enter","Enter",9} };
const Key kR4[] = { {"Shift","Shift",9},{"Z","Z",4},{"X","X",4},{"C","C",4},{"V","V",4},{"B","B",4},{"N","N",4},{"M","M",4},{",",",",4},{".",".",4},{"/","/",4},{"Shift","Shift",7},{"",nullptr,2},{"Up","\x01",4} };
const Key kR5[] = { {"Ctrl","Ctrl",5},{"Super","\x05",5},{"Alt","Alt",5},{"Space","",25},{"Alt","Alt",5},{"Ctrl","Ctrl",6},{"",nullptr,3},{"Left","\x03",4},{"Down","\x02",4},{"Right","\x04",4} };
struct RowDef { const Key* k; int n; };
const RowDef kBoard[6] = { {kR0,18},{kR1,16},{kR2,16},{kR3,13},{kR4,14},{kR5,10} };
const int UNITS = 66;

// is the key part of "Super+Ctrl+Left", "Page Up / Page Down", "Ctrl+Alt+F1-F7"?
bool uses(const char* keys, const char* name){
    if(!name[0]) return false;
    int nl = StrLen(name);
    for(const char* p = keys; *p; ){
        while(*p == ' ' || *p == '/' ){ if(*p == '/' && (p == keys || p[-1] == '+') && (!p[1])) break; p++; }
        const char* e = p;
        while(*e && *e != '+' && !(*e == ' ' && e[1] == '/')) e++;
        if(e == p && *p == '+') e++;                       // "Super++": the plus key itself
        int n = (int)(e - p);
        bool eq = n == nl; for(int i = 0; eq && i < n; i++) eq = p[i] == name[i];
        if(eq) return true;
        if(n == 5 && p[0] == 'F' && p[2] == '-' && name[0] == 'F' && !name[2] && name[1] >= p[1] && name[1] <= p[4]) return true;
        p = e; if(*p == '+') p++;
    }
    return false;
}
bool entry_match(const ShortcutEntry& e){
    if(!s_query[0]) return true;
    if(s_query[0] == '\x1f') return uses(e.keys, s_query + 1);       // a key was pressed in the picture
    return SKit::Match(e.action, s_query) || SKit::Match(e.group, s_query) || SKit::Match(e.keys, s_query);
}

void arrow(int x, int y, int w, int h, int dir, uint32_t c){
    const float cx = (float)x + (float)w * 0.5f, cy = (float)y + (float)h * 0.5f, q = 3.4f;
    static const float d[4][4] = { { 0, -1, 1, 0 }, { 0, 1, 1, 0 }, { -1, 0, 0, 1 }, { 1, 0, 0, 1 } };
    const float dx = d[dir][0], dy = d[dir][1], sx = d[dir][2], sy = d[dir][3];
    Line(cx + dx * q, cy + dy * q, cx - dx * q * 0.4f + sx * q, cy - dy * q * 0.4f + sy * q, 1.6f, c);
    Line(cx + dx * q, cy + dy * q, cx - dx * q * 0.4f - sx * q, cy - dy * q * 0.4f - sy * q, 1.6f, c);
}

void board(){
    const float u = (float)SKit::C.col_w / (float)UNITS;
    const int kh = (int)(u * 3.55f) < 40 ? (int)(u * 3.55f) : 40, gap = 4, H = 6 * (kh + gap) + 6;
    Rect r = Wide(H + 34);
    const Theme& t = T();
    const char* lit = kShortcutTable[s_show].keys;
    const char* only = s_query[0] == '\x1f' ? s_query + 1 : nullptr;
    const int style = SKit::L().ctl, R = style == 1 || style == 5 ? 2 : 5;
    for(int row = 0; row < 6; row++){
        float x = (float)r.x;
        const int y = r.y + row * (kh + gap) + (row ? 6 : 0);
        for(int i = 0; i < kBoard[row].n; i++){
            const Key& k = kBoard[row].k[i];
            const int x0 = (int)x, x1 = (int)(x + (float)k.w * u) - gap;
            x += (float)k.w * u;
            if(!k.face) continue;
            PushId(row * 32 + i);
            Act a = Zone("key", x0, y, r.w ? x1 - x0 : 0, kh, false);
            PopId();
            if(a.click){
                if(only && same(only, k.name)) s_query[0] = 0;
                else { s_query[0] = '\x1f'; StrCpy(s_query + 1, k.name, 40); }
            }
            if(!Drawing() || !r.w) continue;
            const bool on = only ? same(only, k.name) : uses(lit, k.name);
            float v = Spring(a.id ^ 1u, on ? 1.0f : 0.0f, 0), hv = Spring(a.id ^ 2u, a.hover ? 1.0f : 0.0f, 0);
            if(v > 1) v = 1;
            uint32_t base = Mix(t.bg, t.text, t.dark ? 22 : 15), fill = Mix(Mix(base, t.text, (int)(hv * 24)), t.accent, (int)(v * 255));
            uint32_t ink = Mix(t.text2, t.on_accent, (int)(v * 255));
            const int down = (int)(v * 2.0f + 0.5f);
            if(style == 1 || style == 3 || style == 4){
                FillRound(x0, y, x1 - x0, kh, R, t.text);
                FillRound(x0 + 1, y + 1 + (down ? 1 : 0), x1 - x0 - 2, kh - 4 + (down ? 2 : 0), R - 1, Mix(Mix(t.bg, t.text, (int)(hv * 24)), t.accent, (int)(v * 255)));
            } else if(style == 2){
                if(v > 0.02f) FillRound(x0, y, x1 - x0, kh, R, t.accent, (int)(v * 255));
                StrokeRound(x0, y, x1 - x0, kh, R, t.text2, (int)(110 + hv * 100));
            } else {
                FillRound(x0, y + 2, x1 - x0, kh, R, Mix(t.bg, 0xFF000000u, t.dark ? 110 : 46));
                FillRound(x0, y + down, x1 - x0, kh, R, fill);
            }
            const int yy = y + (style == 0 || style == 5 ? down : 0);
            SKit::C.under = fill;
            if(k.face[0] >= 1 && k.face[0] <= 4) arrow(x0, yy, x1 - x0, kh, k.face[0] == 1 ? 0 : k.face[0] == 2 ? 1 : k.face[0] == 3 ? 2 : 3, ink);
            else if(k.face[0] == 5){ const int eh = kh / 2, ew = EmblemW(eh), ex = x0 + (x1 - x0 - ew) / 2, ey = yy + (kh - eh) / 2; EmblemPart(0, ex, ey, eh, ink); EmblemPart(1, ex, ey, eh, ink); }
            else if(k.face[0]){
                const float px = k.face[1] ? 10.5f : 13.0f;
                Text(x0 + (x1 - x0 - TextWidth(px, k.face)) / 2, yy + (kh - (int)(px * 1.25f)) / 2, px, k.face, ink);
            }
            SKit::C.under = t.bg;
        }
    }
    if(Drawing() && r.w){
        char m[96];
        if(only){ StrCpy(m, "Shortcuts with ", 96); StrApp(m, only, 96); }
        else StrCpy(m, kShortcutTable[s_show].action, 96);
        Text(r.x, r.y + H + 10, 14.0f, m, t.text, true);
        const char* h = only ? "Press the key again to see all" : "Press a key to see what it does";
        Text(r.x + r.w - TextWidth(12.5f, h), r.y + H + 11, 12.5f, h, t.text2);
    }
}

int part_w(const char* p, int n){ char b[24]; if(n > 23) n = 23; for(int i = 0; i < n; i++) b[i] = p[i]; b[n] = 0; return TextWidth(13.0f, b, true); }
// "Super + Ctrl + Left" in words, the plus signs quiet. returns the width
int keys_text(int x, int y, const char* keys, bool draw){
    const Theme& t = T();
    int w = 0;
    for(const char* p = keys; *p; ){
        const char* e = p;
        while(*e && *e != '+') e++;
        if(e == p) e++;
        int n = (int)(e - p); if(n > 23) n = 23;
        char b[24]; for(int i = 0; i < n; i++) b[i] = p[i]; b[n] = 0;
        int pw = part_w(p, n);
        if(draw) Text(x + w, y, 13.0f, b, t.text, true);
        w += pw;
        p = e;
        if(*p == '+'){ if(draw) Text(x + w + 5, y, 13.0f, "+", t.text3); w += 5 + TextWidth(13.0f, "+") + 5; p++; }
    }
    return w;
}

void shortcut_row(int i){
    const ShortcutEntry& e = kShortcutTable[i];
    Rect r = Custom(32, false);
    PushId(i);
    Act a = Zone("line", r.x - 10, r.y, r.w ? r.w + 20 : 0, 32, false);
    PopId();
    if(SKit::C.query && SKit::C.query[0] && (SKit::Match(e.action, SKit::C.query) || SKit::Match(e.keys, SKit::C.query))) SKit::C.search_hit = true;
    if(!Drawing() || r.w == 0) return;
    if(a.hover) s_hot = i;
    const Theme& t = T();
    float hv = Spring(a.id ^ 1u, a.hover ? 1.0f : 0.0f, 0);
    if(hv > 0.01f) FillRound(r.x - 10, r.y + 1, r.w + 20, 30, SKit::L().r < 10 ? SKit::L().r : 10, t.hover, (int)(hv * 255));
    int kw = keys_text(0, 0, e.keys, false);
    SKit::TextFit(r.x, r.y + 7, 14.0f, e.action, t.text, r.w - kw - 20);
    keys_text(r.x + r.w - kw, r.y + 8, e.keys, true);
}

void shortcuts_on_show(){
    s_query[0] = 0;
    const char* l = UIConfig::Str("kbd.layout", "us");
    s_layout = 0;
    for(int i = 0; i < KeyLayouts::kLayoutCount; i++) if(same(KeyLayouts::kLayouts[i].id, l)) s_layout = i;
    for(int i = 0; i < kShortcutCount; i++) if(same(kShortcutTable[i].keys, "Super+Space")) s_show = i;
}

void shortcuts_build(){
    if(Drawing()) s_hot = -1;
    board();

    Group("Layout", "Programs opened after a change use it. The picture shows a US keyboard.");
    const char* lnames[KeyLayouts::kLayoutCount];
    for(int i = 0; i < KeyLayouts::kLayoutCount; i++) lnames[i] = KeyLayouts::kLayouts[i].name;
    if(Dropdown("Keyboard layout", lnames, KeyLayouts::kLayoutCount, &s_layout)){
        UIConfig::Set("kbd.layout", KeyLayouts::kLayouts[s_layout].id, true);
        UIConfig::Save();
    }
    EndGroup();

    Group("Shortcuts");
    static char q[48];
    if(s_query[0] == '\x1f') q[0] = 0; else StrCpy(q, s_query, 48);
    if(TextField("Find", q, (int)sizeof(q), "A key or what it should do")) StrCpy(s_query, q, 48);
    EndGroup();

    bool any = false;
    int i = 0;
    while(i < kShortcutCount){
        const char* group = kShortcutTable[i].group;
        int end = i + 1;
        while(end < kShortcutCount && same(group, kShortcutTable[end].group)) end++;
        bool hit = false;
        for(int j = i; j < end; j++) if(entry_match(kShortcutTable[j])){ hit = true; break; }
        if(hit){
            Group(group);
            for(int j = i; j < end; j++) if(entry_match(kShortcutTable[j])) shortcut_row(j);
            EndGroup();
            any = true;
        }
        i = end;
    }
    if(!any) Note("No shortcut like that.");
    if(Drawing() && s_hot >= 0 && s_hot != s_show){ s_show = s_hot; SKit::C.animating = true; }
}

}  // namespace

extern const SettingsModule g_shortcuts_module = {
    "shortcuts", "Keyboard", "", shortcuts_on_show, nullptr, nullptr, nullptr, shortcuts_build
};
// end of file.
