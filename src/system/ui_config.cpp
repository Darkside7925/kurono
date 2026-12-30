// ui configuration implementation. the parser is kept small: one pass, line oriented, `key = value`,
// comment lines and blank lines allowed. values are stored as strings and parsed on demand by the
// typed accessors. the file lives in kvfs, so it survives reboots only inside the live image, which
// matches the way the rest of the project treats config data.
#include "ui_config.h"
#include "../system/limits.h"
#include "key_layouts.h"   // kbd.layout change -> the layout indicator
#include "osd.h"
#include "../fs/kvfs.h"
#include "../drivers/serial.h"

UIConfig::Entry UIConfig::entries[UIConfig::MAX_ENTRIES];
int             UIConfig::entry_count     = 0;
uint32_t        UIConfig::version_counter = 0;
bool            UIConfig::initialized     = false;

static int uic_slen(const char* s){ int n=0; if(s) while(s[n]) n++; return n; }

static bool uic_seq(const char* a, const char* b){
    if(!a||!b) return false;
    int i=0; while(a[i]&&b[i]){ if(a[i]!=b[i]) return false; i++; }
    return a[i]==b[i];
}

static void uic_scpy(char* d, const char* s, int mx){
    int i=0; if(s) while(s[i]&&i<mx-1){ d[i]=s[i]; i++; }
    d[i]=0;
}

static bool uic_is_ws(char c){ return c==' '||c=='\t'||c=='\r'; }

const char* UIConfig::Path(){ return "/etc/kurono/ui.conf"; }

const char* UIConfig::DefaultFile(){
    return
    "#  Kurono OS - UI configuration\n"
    "#\n"
    "#  Format: key = value\n"
    "#  Colors are 0xAARRGGBB hex. Sizes are integers. Bools are 0 or 1.\n"
    "#  Apply changes at runtime with: kurono reload\n"
    "#\n"
    "\n"
    "# taskbar\n"
    "taskbar.height          = 44\n"
    "taskbar.position        = bottom           # bottom | top\n"
    "taskbar.bg              = 0xFF0C0C14\n"
    "taskbar.top_edge        = 0xFF2A2A40\n"
    "taskbar.text            = 0xFFBBBBCC\n"
    "taskbar.start_btn_bg    = 0xFF5C8AFF\n"
    "taskbar.start_btn_hover = 0xFF4470E0\n"
    "taskbar.show_clock      = 1\n"
    "taskbar.show_battery    = 1\n"
    "taskbar.show_wifi       = 1\n"
    "taskbar.show_volume     = 1\n"
    "taskbar.show_search     = 1\n"
    "\n"
    "# desktop\n"
    "desktop.bg              = 0xFF0C0818\n"
    "desktop.icon_text       = 0xFFE8E8F0\n"
    "desktop.icon_selected   = 0xFF2A3860\n"
    "desktop.icon_size       = 56\n"
    "desktop.icon_spacing_x  = 96\n"
    "desktop.icon_spacing_y  = 100\n"
    "desktop.icon_margin_x   = 24\n"
    "desktop.icon_margin_y   = 20\n"
    "desktop.allow_edit      = 1               # 1 allows create/delete on desktop\n"
    "\n"
    "# context menu\n"
    "ctxmenu.bg              = 0xFF121228\n"
    "ctxmenu.border          = 0xFF5C8AFF\n"
    "ctxmenu.text            = 0xFFE8E8F0\n"
    "ctxmenu.item_h          = 30\n"
    "ctxmenu.width           = 180\n"
    "\n"
    "# window manager\n"
    "window.titlebar_height  = 36\n"
    "window.corner_radius    = 10\n"
    "window.shadow_size      = 6\n"
    "window.title_bg         = 0xFF1C1C2E\n"
    "window.title_focused    = 0xFF22223A\n"
    "window.title_text       = 0xFFF0F0F5\n"
    "window.border_focus     = 0xFF6C8CFF\n"
    "window.close_btn        = 0xFFFF5F57\n"
    "window.min_btn          = 0xFFFFBD2E\n"
    "window.max_btn          = 0xFF28C840\n"
    "\n"
    "# display / refresh\n"
    "# Frame pacing is locked to display.refresh_hz when display.vsync = 1.\n"
    "# Supported rates: 30, 60, 75, 120, 144, 165, 240. Any value 24..360 is\n"
    "# accepted but the renderer can only present what the host can sustain.\n"
    "display.refresh_hz      = 60\n"
    "display.vsync           = 1               # 1 paces frames to refresh_hz\n"
    "display.adaptive_sync   = 1               # 1 = drop to half rate if budget overrun\n"
    "\n"
    "# compositor\n"
    "# Window animations and shadows.  animation_speed_ms is the duration of\n"
    "# open/close/minimize transitions; set to 0 for instant.\n"
    "compositor.shadow_enabled       = 1\n"
    "compositor.shadow_radius        = 8       # 0..16 layers\n"
    "compositor.shadow_opacity       = 60      # 0..100 percent\n"
    "compositor.shadow_during_drag   = 0       # 1 keeps shadow visible while dragging\n"
    "compositor.window_animations    = 1\n"
    "compositor.animation_speed_ms   = 90      # 0 = instant\n"
    "compositor.window_alpha         = 255     # default per-window opacity 0..255\n"
    "compositor.frosted_titlebar     = 1\n"
    "compositor.reduced_motion       = 0       # 1 disables all animations\n"
    "\n"
    "# magnifier (screen zoom, settings > accessibility)\n"
    "# zoom is a percent (100..1600, 250 = 2.5x); mode 0 follows the pointer,\n"
    "# 1 pushes at the edge, 2 keeps it centred; lens_size is the lens side as\n"
    "# a percent of the shorter screen side. super+= / super+- change the zoom,\n"
    "# super+alt+m toggles, super+esc turns it off. (ds)\n"
    "mag.on                  = 0\n"
    "mag.zoom                = 200\n"
    "mag.mode                = 0\n"
    "mag.lens                = 0\n"
    "mag.lens_size           = 40\n"
    "mag.smooth              = 1\n"
    "mag.invert              = 0\n"
    "# on-screen indicators\n"
    "# The small pill shown for the volume, brightness and lock keys. Position\n"
    "# is bottom centre or top centre.\n"
    "osd.enabled             = 1               # 1 shows the indicators\n"
    "osd.position            = bottom          # bottom | top\n"
    "\n"
    "# task manager\n"
    "taskmgr.row_h           = 20\n"
    "taskmgr.allow_kill      = 1               # 1 enables Kill/Restart menu\n"
    "\n"
    "# search\n"
    "search.index_files      = 1               # 0 = apps/settings/answers only\n"
    "search.exclude          = .cache,.git,node_modules,vmshare\n"
    "search.max_files        = 12000           # index bound (1000..50000)\n"
    "# battery\n"
    "# Battery saver: turn on by hand or automatically at or below the\n"
    "# threshold while discharging; it always turns off again when charging.\n"
    "# power.critical.action: 0 = warn only, 1 = sleep, 2 = shut down, after a\n"
    "# 60 s countdown the user can cancel.\n"
    "power.saver.auto         = 1\n"
    "power.saver.threshold    = 20\n"
    "power.critical.action    = 2\n"
    "\n";
}

int UIConfig::Find(const char* key){
    for(int i=0;i<entry_count;i++){
        if(entries[i].used && uic_seq(entries[i].key, key)) return i;
    }
    return -1;
}

void UIConfig::Put(const char* key, const char* val){
    // a newline in either would write a second setting into ui.conf, a switch among them
    for(const char* c = key; c && *c; c++) if((unsigned char)*c <= ' ' || *c == '=' || *c == '#') return;
    for(const char* c = val; c && *c; c++) if(*c == '\n' || *c == '\r') return;
    int idx = Find(key);
    if(idx < 0){
        if(entry_count >= (int)Limits::Cap(Limits::UICONF)) { Limits::Full(Limits::UICONF); return; }
        idx = entry_count++;
        Limits::Used(Limits::UICONF, (uint32_t)entry_count);
        entries[idx].used = true;
    }
    uic_scpy(entries[idx].key, key, MAX_KEY_LEN);
    uic_scpy(entries[idx].val, val, MAX_VAL_LEN);
}

void UIConfig::Clear(){
    for(int i=0;i<MAX_ENTRIES;i++){
        entries[i].used = false;
        entries[i].key[0] = 0;
        entries[i].val[0] = 0;
    }
    entry_count = 0;
}

void UIConfig::ParseLine(const char* line){
    if(!line) return;
    // skip leading whitespace
    int i = 0;
    while(line[i] && uic_is_ws(line[i])) i++;
    if(!line[i] || line[i]=='#' || line[i]=='\n') return;

    // extract key
    char key[MAX_KEY_LEN]; int ki = 0;
    while(line[i] && line[i]!='=' && !uic_is_ws(line[i]) && ki<MAX_KEY_LEN-1){
        key[ki++] = line[i++];
    }
    key[ki] = 0;
    if(ki == 0) return;

    // expect '=' (possibly after whitespace)
    while(line[i] && uic_is_ws(line[i])) i++;
    if(line[i] != '=') return;
    i++;
    while(line[i] && uic_is_ws(line[i])) i++;

    // extract value up to eol or '#' (comment)
    char val[MAX_VAL_LEN]; int vi = 0;
    while(line[i] && line[i]!='\n' && line[i]!='#' && vi<MAX_VAL_LEN-1){
        val[vi++] = line[i++];
    }
    // trim trailing whitespace
    while(vi > 0 && uic_is_ws(val[vi-1])) vi--;
    val[vi] = 0;
    if(vi == 0) return;

    Put(key, val);
}

uint32_t UIConfig::ParseHex(const char* s, uint32_t fallback){
    if(!s || !s[0]) return fallback;
    int i = 0;
    if(s[0]=='0' && (s[1]=='x'||s[1]=='X')) i = 2;
    uint32_t v = 0;
    bool any = false;
    while(s[i]){
        char c = s[i++];
        uint32_t d;
        if(c>='0' && c<='9') d = (uint32_t)(c-'0');
        else if(c>='a' && c<='f') d = (uint32_t)(c-'a'+10);
        else if(c>='A' && c<='F') d = (uint32_t)(c-'A'+10);
        else break;
        v = (v<<4) | d;
        any = true;
    }
    return any ? v : fallback;
}

int UIConfig::ParseInt(const char* s, int fallback){
    if(!s || !s[0]) return fallback;
    int i = 0; int sign = 1;
    if(s[0]=='-'){ sign=-1; i=1; }
    int v = 0; bool any = false;
    while(s[i]>='0' && s[i]<='9'){
        v = v*10 + (s[i]-'0');
        i++; any = true;
    }
    return any ? v*sign : fallback;
}

void UIConfig::Init(){
    if(initialized) return;
    initialized = true;

    // ensure parent directory exists
    KVFS::Mkdirs("/etc/kurono");

    // write default file on first boot if missing
    if(!KVFS::Exists(Path())){
        KVFS::WriteString(Path(), DefaultFile());
        SerialLogger::Log("[UIConfig] wrote default config to ");
        SerialLogger::Log(Path());
        SerialLogger::Log("\r\n");
    }

    Load();
}

void UIConfig::Load(){
    Clear();

    // read config file into buffer
    static char buf[4096];
    int n = KVFS::ReadString(Path(), buf, sizeof(buf));
    if(n <= 0){
        // no file - rely on fallbacks. still counts as a successful load.
        SerialLogger::Log("[UIConfig] no config file, using defaults\r\n");
        return;
    }

    // walk lines
    int start = 0;
    for(int i=0; i<=n; i++){
        if(i==n || buf[i]=='\n'){
            char save = buf[i];
            buf[i] = 0;
            ParseLine(buf + start);
            buf[i] = save;
            start = i + 1;
        }
    }

    SerialLogger::Log("[UIConfig] loaded ");
    SerialLogger::LogDec(entry_count);
    SerialLogger::Log(" entries\r\n");
}

bool UIConfig::Reload(){
    Load();
    version_counter++;
    return true;
}

uint32_t UIConfig::Version(){ return version_counter; }

// runtime mutators
void UIConfig::Set(const char* key, const char* value, bool persist){
    if(!key || !value) return;
    // a keyboard layout switch from the kernel Settings build, from the ring-3 one
    // through KSS_SET, or from the setup screen shows the layout name. it does so only
    // on a real change, since pages and the setup screen rewrite the key. osd ignores
    // this until LoadSettings() runs at boot.
    const char* layout_name = nullptr;
    if(uic_seq(key, "kbd.layout") && !uic_seq(Str("kbd.layout", "us"), value)){
        for(int i=0;i<KeyLayouts::kLayoutCount;i++)
            if(uic_seq(KeyLayouts::kLayouts[i].id, value)){
                layout_name = KeyLayouts::kLayouts[i].name;
                break;
            }
    }
    Put(key, value);
    version_counter++;
    if(layout_name) Osd::ShowLayout(layout_name);
    if(persist) Save();
}

void UIConfig::SetColor(const char* key, uint32_t argb, bool persist){
    char buf[16];
    static const char* hexd = "0123456789ABCDEF";
    buf[0]='0'; buf[1]='x';
    for(int i=0;i<8;i++){
        buf[2+i] = hexd[(argb >> ((7-i)*4)) & 0xF];
    }
    buf[10]=0;
    Set(key, buf, persist);
}

void UIConfig::SetInt(const char* key, int v, bool persist){
    char buf[16]; int p=0; bool neg = v<0; unsigned u = neg?(unsigned)-v:(unsigned)v;
    char tmp[16]; int t=0; if(u==0) tmp[t++]='0'; while(u){ tmp[t++]='0'+(u%10); u/=10; }
    if(neg) buf[p++]='-';
    while(t>0) buf[p++]=tmp[--t];
    buf[p]=0;
    Set(key, buf, persist);
}

bool UIConfig::Save(){
    // serialize current entries as "key = value\n" lines.
    static char out[8192];
    int p = 0;
    // margin must cover one full entry (key 48 + " = " 3 + val 48 + "\n" 1 +
    // the trailing nul) or a near-boundary entry overruns `out` into BSS.
    for(int i=0;i<entry_count && p < (int)sizeof(out)-104; i++){
        if(!entries[i].used) continue;
        int kl = uic_slen(entries[i].key);
        int vl = uic_slen(entries[i].val);
        for(int j=0;j<kl;j++) out[p++] = entries[i].key[j];
        out[p++] = ' '; out[p++] = '='; out[p++] = ' ';
        for(int j=0;j<vl;j++) out[p++] = entries[i].val[j];
        out[p++] = '\n';
    }
    out[p] = 0;
    return KVFS::WriteString(Path(), out) >= 0;
}

uint32_t UIConfig::Color(const char* key, uint32_t fallback){
    int idx = Find(key);
    if(idx < 0) return fallback;
    return ParseHex(entries[idx].val, fallback);
}

int UIConfig::Int(const char* key, int fallback){
    int idx = Find(key);
    if(idx < 0) return fallback;
    return ParseInt(entries[idx].val, fallback);
}

bool UIConfig::Bool(const char* key, bool fallback){
    int idx = Find(key);
    if(idx < 0) return fallback;
    const char* v = entries[idx].val;
    if(v[0]=='1' || uic_seq(v,"true") || uic_seq(v,"yes") || uic_seq(v,"on")) return true;
    if(v[0]=='0' || uic_seq(v,"false")|| uic_seq(v,"no")  || uic_seq(v,"off")) return false;
    return fallback;
}

const char* UIConfig::Str(const char* key, const char* fallback){
    int idx = Find(key);
    if(idx < 0) return fallback;
    return entries[idx].val;
}
