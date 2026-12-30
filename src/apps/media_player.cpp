//  kurono os - media player: opens on the music library, plays what is picked
//  no kernel headers: windows, drawing, input and files come from kui, sound from MpAudio, so this
//  file builds for ring 3 and for the in-kernel fallback window.
#include "media_player.h"
#include "media_audio.h"
#ifdef KUI_BACKEND_WAYLAND
#include "media_video.h"
#include <stdio.h>
#include <dirent.h>
#include <signal.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#define MP_APPLOG(ev, detail) kui::Log("media", (ev))
#else
#include "../system/logging.h"
#include "denji_app.h"
#include "../kernel/taskmem.h"   // kurono.taskmem=1 app scopes
#define MP_APPLOG(ev, detail) RuntimeLog::LogAppEvent("media", (ev), (detail))
#endif

int MediaPlayerApp::win_id = -1;

namespace {

kui::Window*  g_win = nullptr;
PlaylistEntry g_list[MP_MAX_TRACKS];
int   g_count = 0;
int   g_sel = 0, g_cur = -1, g_scroll = 0;
bool  g_paused = false, g_playing = false;
bool  g_folder_view = false;     // the list is one opened folder, not the library
char  g_folder[240];
char  g_status[200];             // why a file cannot be played
int   g_vol = 80;
int   g_drag = 0;                // 1 seek, 2 volume
int   g_drag_pct = 0;
uint32_t g_drawn_s = 0xFFFFFFFFu;

int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void scpy(char* d, const char* s, int max) { int i = 0; while (s && s[i] && i < max - 1) { d[i] = s[i]; i++; } d[i] = 0; }
void scat(char* d, const char* s, int max) { int n = slen(d); scpy(d + n, s, max - n); }
bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
char low(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }
bool ends(const char* s, const char* suf) {
    int a = slen(s), b = slen(suf);
    if (b > a) return false;
    for (int i = 0; i < b; i++) if (low(s[a - b + i]) != suf[i]) return false;
    return true;
}
const char* const k_audio[] = { ".mp3", ".flac", ".ogg", ".m4a", ".aac", ".wav", ".wma", ".opus", ".oga" };
const char* const k_video[] = { ".mp4", ".mkv", ".webm", ".avi", ".mov", ".m4v", ".kvid", ".kvd" };
bool is_media(const char* n);
bool is_audio(const char* n) { for (const char* e : k_audio) if (ends(n, e)) return true; return false; }
bool is_video(const char* n) { for (const char* e : k_video) if (ends(n, e)) return true; return false; }
bool is_media(const char* n) {
#ifdef KUI_BACKEND_WAYLAND
    return is_audio(n) || is_video(n);
#else
    return is_audio(n);
#endif
}
const char* base_of(const char* p) { const char* b = p; for (; *p; p++) if (*p == '/') b = p + 1; return b; }

void add_track(const char* path) {
    if (g_count >= MP_MAX_TRACKS || slen(path) >= (int)sizeof(g_list[0].path)) return;
    PlaylistEntry& e = g_list[g_count++];
    scpy(e.path, path, sizeof(e.path));
    scpy(e.name, base_of(path), sizeof(e.name));
    int dot = -1;
    for (int i = 0; e.name[i]; i++) if (e.name[i] == '.') dot = i;
    e.kind[0] = 0;
    if (dot > 0) {
        for (int i = 0; i < 7 && e.name[dot + 1 + i]; i++) {
            char c = e.name[dot + 1 + i];
            e.kind[i] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
            e.kind[i + 1] = 0;
        }
        e.name[dot] = 0;
    }
}

// the audio files of one folder, `depth` folders further down too
void scan_dir(const char* dir, int depth) {
    char full[256];
#ifdef KUI_BACKEND_WAYLAND
    // readdir: windows music has names far past kui's 63 byte entries
    DIR* d = opendir(dir);
    if (!d) return;
    while (struct dirent* de = readdir(d)) {
        if (de->d_name[0] == '.' || slen(dir) + slen(de->d_name) + 2 > (int)sizeof(full)) continue;
        scpy(full, dir, sizeof(full)); scat(full, "/", sizeof(full)); scat(full, de->d_name, sizeof(full));
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (depth > 0) scan_dir(full, depth - 1); }
        else if (is_media(de->d_name)) add_track(full);
    }
    closedir(d);
#else
    kui::DirEntry* kids = (kui::DirEntry*)kui::Alloc(sizeof(kui::DirEntry) * 64);
    if (!kids) return;
    int n = kui::Fs::ListDir(dir, kids, 64);
    for (int i = 0; i < n; i++) {
        scpy(full, dir, sizeof(full)); scat(full, "/", sizeof(full)); scat(full, kids[i].name, sizeof(full));
        if (kids[i].dir) { if (depth > 0) scan_dir(full, depth - 1); }
        else if (is_audio(kids[i].name)) add_track(full);
    }
    kui::Free(kids);
#endif
}

void sort_tracks() {
    for (int i = 1; i < g_count; i++) {
        static PlaylistEntry t;
        t = g_list[i];
        int j = i - 1;
        while (j >= 0) {
            const char* a = g_list[j].path; const char* b = t.path;
            while (*a && low(*a) == low(*b)) { a++; b++; }
            if ((unsigned char)low(*a) <= (unsigned char)low(*b)) break;
            g_list[j + 1] = g_list[j]; j--;
        }
        g_list[j + 1] = t;
    }
}

// the list changes under a track that plays: find it again
void reload(const char* keep_path) {
    char cur[240] = "";
    if (g_cur >= 0 && g_cur < g_count) scpy(cur, g_list[g_cur].path, sizeof(cur));
    g_count = 0;
    if (g_folder_view) scan_dir(g_folder, 0);
    else {
        scan_dir("/home/user/Videos", 8);
        scan_dir("/home/user/Music", 8);
        scan_dir("/home/user/Downloads", 0);
    }
    sort_tracks();
    g_cur = -1; g_sel = 0; g_scroll = 0;
    for (int i = 0; i < g_count; i++) {
        if (cur[0] && seq(g_list[i].path, cur)) g_cur = i;
        if (keep_path && seq(g_list[i].path, keep_path)) g_sel = i;
    }
}

void repaint() { if (g_win) g_win->Invalidate(); }

#ifdef KUI_BACKEND_WAYLAND
// the lengths are read one file at a time while the window runs
struct Len { char path[240]; int ms; };
Len g_len[MP_MAX_TRACKS];
int g_len_n = 0, g_len_at = -1;
char g_len_path[240];

int length_of(const char* path) {
    for (int i = 0; i < g_len_n; i++) if (seq(g_len[i].path, path)) return g_len[i].ms;
    return -1;
}
// the pictures of the videos, made after the lengths. state 0 none yet, 1 there, 2 cannot
struct Thumb { char path[240]; uint32_t* px; };
Thumb g_thumb[MP_MAX_TRACKS];
int g_thumb_n = 0;
char g_thumb_path[240];

const Thumb* thumb_of(const char* path) {
    for (int i = 0; i < g_thumb_n; i++) if (seq(g_thumb[i].path, path)) return &g_thumb[i];
    return nullptr;
}
bool pump_thumbs() {
    static uint32_t buf[MpVideo::THUMB_W * MpVideo::THUMB_H];
    bool new_one = false;
    if (MpVideo::ThumbBusy()) {
        bool got = false;
        if (!MpVideo::ThumbPoll(buf, &got)) return false;
        if (g_thumb_n < MP_MAX_TRACKS) {
            Thumb& t = g_thumb[g_thumb_n++];
            scpy(t.path, g_thumb_path, sizeof(t.path));
            t.px = got ? (uint32_t*)kui::Alloc(sizeof(buf)) : nullptr;
            if (t.px) memcpy(t.px, buf, sizeof(buf));
            new_one = true;
        }
    }
    for (int i = 0; i < g_count && g_thumb_n < MP_MAX_TRACKS; i++) {
        if (!is_video(g_list[i].path) || thumb_of(g_list[i].path)) continue;
        scpy(g_thumb_path, g_list[i].path, sizeof(g_thumb_path));
        MpVideo::ThumbStart(g_thumb_path);
        break;
    }
    return new_one;
}

// true when a new length arrived
bool pump_lengths() {
    bool got = false;
    int ms = 0;
    if (MpVideo::LengthBusy()) {
        if (!MpVideo::LengthPoll(&ms)) return false;
        if (g_len_n >= MP_MAX_TRACKS) g_len_n = 0;
        scpy(g_len[g_len_n].path, g_len_path, sizeof(g_len_path));
        g_len[g_len_n++].ms = ms;
        got = true;
    }
    for (int i = 0; i < g_count; i++) {
        if (length_of(g_list[i].path) >= 0) continue;
        scpy(g_len_path, g_list[i].path, sizeof(g_len_path));
        MpVideo::LengthStart(g_len_path);
        break;
    }
    return got;
}

bool g_video = false;            // the picture is up
bool g_has_sound = false;
MpVideo::Info g_info;
int      g_clock_base = 0;       // media time at g_clock_t0
uint32_t g_clock_t0 = 0;
uint32_t g_ui_t = 0;             // last pointer or key: the controls of a full screen fade on it
uint32_t g_stat_t = 0;
bool     g_first_frame = false;
uint32_t g_budget = 240000000;    // bytes a second of raw picture; halved when the picture falls behind
int      g_start_clock = 0;
uint32_t g_draws = 0;

// media time now. the wall clock runs it, the sound card corrects it gently
int video_clock() {
    uint32_t now = kui::NowMs();
    int c = g_paused || !g_first_frame ? g_clock_base : g_clock_base + (int)(now - g_clock_t0);
    if (g_has_sound && !g_paused && g_first_frame && MpAudio::Active() && !MpAudio::Finished()) {
        int a = MpAudio::PositionMs(), d = a - c;
        if (d > 80 || d < -80) c = a;
        else c += d / 16;
        g_clock_base = c; g_clock_t0 = now;
    }
    return c;
}
void video_stop() {
    if (!g_video) return;
    kui::WatchFd(MpVideo::WakeFd(), false);
    MpVideo::Stop();
    g_video = false;
}
#endif

void cannot(int i, const char* why) {
    scpy(g_status, "Can't play ", sizeof(g_status));
    scat(g_status, i >= 0 ? g_list[i].name : "this file", 60 + 11);
    scat(g_status, ". ", sizeof(g_status));
    scat(g_status, why, sizeof(g_status));
    MP_APPLOG("cannot-play", g_status);
    repaint();
}
void fail(int i) { cannot(i, MpAudio::Error()); }

void play_index(int i, int at_sec = 0) {
    if (i < 0 || i >= g_count) return;
    g_status[0] = 0;
    g_cur = g_sel = i;
    g_paused = false;
#ifdef KUI_BACKEND_WAYLAND
    fprintf(stderr, "[media] play %s at %d s (%u ms)\n", g_list[i].path, at_sec, kui::NowMs());
    video_stop();
    MpAudio::Stop();
    MpVideo::Info in;
    if (access(g_list[i].path, R_OK) != 0 || !MpVideo::Probe(g_list[i].path, &in)) {
        g_playing = false;
        cannot(i, "Not a media file, or it cannot be read.");
        return;
    }
    bool sound = in.acodec[0] && MpVideo::AudioCodecOk(in.acodec);
    if (is_video(g_list[i].path) && in.w) {
        if (!MpVideo::VideoCodecOk(in.vcodec)) {
            char why[96]; snprintf(why, sizeof(why), "The %s video format is not supported.", in.vcodec);
            g_playing = false; cannot(i, why);
            return;
        }
        kui::Size sc = kui::ScreenSize(g_win);
        g_info = in;
        if (at_sec == 0) g_budget = 240000000;
        g_video = MpVideo::Start(g_list[i].path, in, at_sec * 1000, sc.w > 0 ? sc.w : 2560, sc.h > 0 ? sc.h : 1600, g_budget);
        g_start_clock = at_sec * 1000;
        if (!g_video) { g_playing = false; cannot(i, "The decoder could not start."); return; }
        kui::WatchFd(MpVideo::WakeFd(), true);
        g_has_sound = sound && MpAudio::Start(g_list[i].path, at_sec);
        if (g_has_sound) MpAudio::Pause(true);   // starts with the first picture
        else if (in.acodec[0]) snprintf(g_status, sizeof(g_status), "No sound: the %s format is not supported.", in.acodec);
        g_clock_base = at_sec * 1000; g_first_frame = false; g_ui_t = g_stat_t = kui::NowMs();
        g_playing = true;
        MpAudio::SetMasterVolume(g_vol);
        if (g_win) g_win->RequestAnimationFrame();
        repaint();
        return;
    }
    if (!sound) {
        char why[96];
        if (in.acodec[0]) snprintf(why, sizeof(why), "The %s format is not supported.", in.acodec);
        else snprintf(why, sizeof(why), "This file has no sound.");
        g_playing = false; cannot(i, why);
        return;
    }
#endif
    g_playing = MpAudio::Start(g_list[i].path, at_sec);
    MpAudio::SetMasterVolume(g_vol);
    if (!g_playing) fail(i);
    if (g_win) g_win->RequestAnimationFrame();
    repaint();
}

void open_path(const char* path) {
    if (!path || !path[0]) return;
    if (is_video(path)) {
#ifdef KUI_BACKEND_WAYLAND
        if (ends(path, ".kvid") || ends(path, ".kvd")) { kui::Launch::App("denji", path); return; }
#else
        DenjiApp::OpenFile(path);
        return;
#endif
    }
    int at = -1;
    for (int i = 0; i < g_count; i++) if (seq(g_list[i].path, path)) at = i;
    if (at < 0) {
        // not in the list: show the folder it sits in, so next and previous walk it
        scpy(g_folder, path, sizeof(g_folder));
        int cut = -1;
        for (int i = 0; g_folder[i]; i++) if (g_folder[i] == '/') cut = i;
        g_folder[cut > 0 ? cut : 1] = 0;
        g_folder_view = true;
        reload(path);
        for (int i = 0; i < g_count; i++) if (seq(g_list[i].path, path)) at = i;
        if (at < 0) { add_track(path); at = g_count - 1; }
    }
    play_index(at);
}

// layout, all in content pixels
int S(int v) { return v * kui::CurrentTheme().ui_scale / 100; }
struct Layout {
    int w, h, pad, head_h, list_y, list_h, row_h, rows, foot_y, seek_x, seek_y, seek_w, btn_y, btn, prev_x, play_x, next_x, vol_x, vol_w;
    int link_x, link_w;   // the two header buttons
};
Layout layout(int w, int h) {
    Layout l;
    l.w = w; l.h = h; l.pad = S(16); l.head_h = S(52); l.row_h = S(32);
    int foot_h = S(104);
    l.list_y = l.head_h; l.foot_y = h - foot_h;
    l.list_h = l.foot_y - l.list_y - S(22);
    l.rows = l.list_h / l.row_h; if (l.rows < 1) l.rows = 1;
    l.seek_x = l.pad + S(44); l.seek_y = l.foot_y + S(30); l.seek_w = w - 2 * l.seek_x;
    l.btn = S(36); l.btn_y = l.foot_y + S(56);
    l.play_x = w / 2 - l.btn / 2; l.prev_x = l.play_x - l.btn - S(10); l.next_x = l.play_x + l.btn + S(10);
    l.vol_w = S(96); l.vol_x = w - l.pad - l.vol_w;
    l.link_w = S(76); l.link_x = w - l.pad - l.link_w;
    return l;
}

void fmt_time(int ms, char* out) {
    int s = ms / 1000; if (s < 0) s = 0;
    int m = s / 60; s %= 60;
    char t[16]; int n = 0;
    do { t[n++] = (char)('0' + m % 10); m /= 10; } while (m && n < 6);
    int p = 0;
    while (n) out[p++] = t[--n];
    out[p++] = ':'; out[p++] = (char)('0' + s / 10); out[p++] = (char)('0' + s % 10); out[p] = 0;
}

void button(kui::Canvas& c, int x, int y, int w, int h, const char* label, kui::Color fill, kui::Color ink, float px) {
    c.RoundRect(x, y, w, h, h / 2, fill, 255);
    c.TextCenter(x + w / 2, y + (h - (int)px) / 2 - 1, kui::Face::SansBold, px, label, ink);
}

void tri(kui::Canvas& c, int cx, int cy, int r, int dir, kui::Color col) {   // play, previous, next marks
    for (int i = -r; i <= r; i++) {
        int len = 2 * r - 2 * (i < 0 ? -i : i);
        if (len <= 0) continue;
        c.FillRect(dir > 0 ? cx - r * 3 / 4 : cx + r * 3 / 4 - len * 3 / 4, cy + i, len * 3 / 4 + 1, 1, col);
    }
}

int duration() {
#ifdef KUI_BACKEND_WAYLAND
    if (g_video) return g_info.dur_ms;
#endif
    return MpAudio::DurationMs();
}
int position() {
#ifdef KUI_BACKEND_WAYLAND
    if (g_video) return video_clock();
#endif
    return MpAudio::PositionMs();
}

#ifdef KUI_BACKEND_WAYLAND
// the video view: the picture, and a bar that leaves a full screen alone after a moment
struct VBar { bool on; int y, h, play_x, seek_x, seek_w, vol_x, vol_w, full_x, back_x; };
VBar vbar(int w, int h, bool full) {
    VBar b;
    b.h = S(52); b.y = h - b.h;
    b.on = !full || kui::NowMs() - g_ui_t < 2500 || g_paused;
    b.back_x = S(10); b.play_x = S(80); b.seek_x = S(172);
    b.full_x = w - S(72); b.vol_w = S(80); b.vol_x = b.full_x - b.vol_w - S(16);
    b.seek_w = b.vol_x - b.seek_x - S(72);
    if (b.seek_w < S(40)) b.seek_w = S(40);
    return b;
}

void DrawVideo(kui::Window& w, kui::Canvas& c) {
    int cw = c.Width(), ch = c.Height();
    bool full = w.Fullscreen();
    VBar b = vbar(cw, ch, full);
    int area_h = full ? ch : ch - b.h;
    int clock = video_clock();
    int pw = 0, ph = 0;
    bool new_one = false;
    if (MpVideo::Due(clock, cw, area_h, &pw, &ph, &new_one)) {
        // only the bars beside the picture are filled: a full screen fill is 16 mb a frame
        int x0 = (cw - pw) / 2, y0 = (area_h - ph) / 2, stride = 0;
        c.FillRect(0, 0, cw, y0, 0xFF000000);
        c.FillRect(0, y0 + ph, cw, ch - y0 - ph, 0xFF000000);
        c.FillRect(0, y0, x0, ph, 0xFF000000);
        c.FillRect(x0 + pw, y0, cw - x0 - pw, ph, 0xFF000000);
        // the picture is converted straight into the window's own buffer
        uint32_t* out = c.Pixels(x0, y0, pw, ph, &stride);
        if (out) MpVideo::Draw(out, stride, pw, ph);
        if (!g_first_frame && out) {   // the clock and the sound start with the picture
            g_first_frame = true;
            g_clock_t0 = kui::NowMs();
            if (g_has_sound && !g_paused) MpAudio::Pause(false);
        }
    } else c.FillRect(0, 0, cw, ch, 0xFF000000);
    g_draws++;
    if (g_status[0]) c.TextFit(S(12), S(8), kui::Face::Sans, (float)S(13), g_status, 0xFFFFFFFF, cw - S(24));
    if (!b.on) return;
    float fs = (float)S(12);
    c.FillRectAlpha(0, b.y, cw, b.h, 200, 0xFF101010);
    int ty = b.y + b.h / 2 - S(8);
    c.Text(b.back_x + S(4), ty, kui::Face::SansBold, fs, "Library", 0xFFFFFFFF);
    c.Text(b.play_x, ty, kui::Face::SansBold, fs, g_paused ? "Play" : "Pause", 0xFFFFFFFF);
    char a[16], d[16];
    int pos = g_drag == 1 ? (int)((int64_t)g_info.dur_ms * g_drag_pct / 100) : clock;
    if (g_info.dur_ms && pos > g_info.dur_ms) pos = g_info.dur_ms;
    fmt_time(pos, a); fmt_time(g_info.dur_ms, d);
    c.Text(b.seek_x - S(44), ty, kui::Face::Sans, fs, a, 0xFFFFFFFF);
    c.Text(b.seek_x + b.seek_w + S(8), ty, kui::Face::Sans, fs, d, 0xFFBBBBBB);
    int sy = b.y + b.h / 2 - S(2);
    c.FillRect(b.seek_x, sy, b.seek_w, S(4), 0xFF555555);
    if (g_info.dur_ms) c.FillRect(b.seek_x, sy, (int)((int64_t)b.seek_w * pos / g_info.dur_ms), S(4), kui::CurrentTheme().pal.accent);
    c.FillRect(b.vol_x, sy, b.vol_w, S(4), 0xFF555555);
    c.FillRect(b.vol_x, sy, b.vol_w * g_vol / 100, S(4), 0xFFFFFFFF);
    c.Text(b.full_x + S(8), ty, kui::Face::SansBold, fs, full ? "Window" : "Full", 0xFFFFFFFF);
}
#endif

}  // namespace

void MediaPlayerApp::OnFrame(kui::Window& w, kui::Canvas& c, uint32_t now_ms) {
    (void)now_ms;
    const kui::Theme& th = kui::CurrentTheme();
    // a shell theme brings its own app colours, the plain desktop only the palette
    kui::AppColors t = th.app;
    if (!kui::Themed(th)) {
        t.win = th.pal.panel; t.card = th.pal.panel2; t.line = kui::Mix(th.pal.panel, th.pal.text, 48); t.text = th.pal.text; t.text2 = th.pal.text2;
        t.sel = kui::Mix(th.pal.panel, th.pal.accent, 80); t.accent = th.pal.accent; t.accent_ink = 0xFFFFFFFF; t.danger = th.pal.danger;
        t.win |= 0xFF000000u; t.card |= 0xFF000000u;
    }
    Layout l = layout(c.Width(), c.Height());
    float f = 14.0f * th.ui_scale / 100.0f, fs = 12.0f * th.ui_scale / 100.0f;

#ifdef KUI_BACKEND_WAYLAND
    w.SetDarkBody(g_video && g_playing);   // the picture is up: black body, dark title bar
    if (g_video && g_playing) { DrawVideo(w, c); return; }
#endif
    c.FillRect(0, 0, l.w, l.h, t.win);
    c.TextFit(l.pad, S(14), kui::Face::SansBold, 20.0f * th.ui_scale / 100.0f,
              g_folder_view ? base_of(g_folder) : "Library", t.text, l.w - S(220));
    if (g_folder_view) button(c, l.link_x, S(13), l.link_w, S(28), "Library", t.card, t.text, fs);

    if (!g_count) {
        c.TextCenter(l.w / 2, l.list_y + l.list_h / 2 - S(18), kui::Face::SansBold, f, "Nothing here yet", t.text);
        c.TextCenter(l.w / 2, l.list_y + l.list_h / 2 + S(6), kui::Face::Sans, fs, "Put files in Videos or Music, or open them from Files.", t.text2);
    }
    if (g_scroll > g_count - l.rows) g_scroll = g_count - l.rows;
    if (g_scroll < 0) g_scroll = 0;
    for (int r = 0; r < l.rows && g_scroll + r < g_count; r++) {
        int i = g_scroll + r, y = l.list_y + r * l.row_h;
        if (i == g_sel) c.RoundRect(l.pad - S(8), y, l.w - 2 * l.pad + S(16), l.row_h - S(2), S(8), t.sel, 255);
        kui::Color ink = i == g_cur && g_playing ? t.accent : t.text;
        kui::Color dim = i == g_sel ? ink : t.text2;
        if (i == g_cur && g_playing) tri(c, l.pad + S(6), y + l.row_h / 2 - 1, S(5), 1, t.accent);
        int tx = l.pad + S(20);
#ifdef KUI_BACKEND_WAYLAND
        const Thumb* th_ = thumb_of(g_list[i].path);
        if (th_ && th_->px) {
            kui::Rect r_ = { tx, y + (l.row_h - S(27)) / 2 - 1, S(48), S(27) };
            c.BlitScaledFast(r_, th_->px, MpVideo::THUMB_W, MpVideo::THUMB_H, MpVideo::THUMB_W);
        }
#endif
        tx += S(56);
        c.TextFit(tx, y + (l.row_h - (int)f) / 2 - 2, kui::Face::Sans, f, g_list[i].name, ink, l.w - 2 * l.pad - S(196));
#ifdef KUI_BACKEND_WAYLAND
        int ms = length_of(g_list[i].path);
        if (ms > 0) {
            char lt[16]; fmt_time(ms, lt);
            c.Text(l.w - l.pad - S(48) - kui::MeasureWidth(kui::Face::Sans, fs, lt), y + (l.row_h - (int)fs) / 2 - 2, kui::Face::Sans, fs, lt, dim);
        }
#endif
        c.Text(l.w - l.pad - kui::MeasureWidth(kui::Face::Sans, fs, g_list[i].kind), y + (l.row_h - (int)fs) / 2 - 2,
               kui::Face::Sans, fs, g_list[i].kind, dim);
    }

    c.FillRect(0, l.foot_y - S(1), l.w, 1, t.line);
    if (g_status[0]) c.TextFit(l.pad, l.foot_y - S(20), kui::Face::Sans, fs, g_status, t.danger, l.w - 2 * l.pad);
    const char* now = g_cur >= 0 && g_cur < g_count && g_playing ? g_list[g_cur].name : "Nothing playing";
    c.TextFit(l.pad, l.foot_y + S(8), kui::Face::SansBold, fs, now, g_playing ? t.text : t.text2, l.w - 2 * l.pad);

    int pos = g_playing ? MpAudio::PositionMs() : 0, dur = g_playing ? duration() : 0;
    if (g_drag == 1 && dur) pos = (int)((int64_t)dur * g_drag_pct / 100);
    if (dur && pos > dur) pos = dur;
    char a[16], b[16];
    fmt_time(pos, a); fmt_time(dur, b);
    c.Text(l.pad, l.seek_y - S(6), kui::Face::Sans, fs, a, t.text2);
    c.Text(l.w - l.pad - kui::MeasureWidth(kui::Face::Sans, fs, dur ? b : "-:--"), l.seek_y - S(6), kui::Face::Sans, fs, dur ? b : "-:--", t.text2);
    c.RoundRect(l.seek_x, l.seek_y, l.seek_w, S(4), S(2), t.line, 255);
    if (dur) {
        int fw = (int)((int64_t)l.seek_w * pos / dur);
        c.RoundRect(l.seek_x, l.seek_y, fw, S(4), S(2), t.accent, 255);
        c.Circle(l.seek_x + fw, l.seek_y + S(2), S(6), t.accent, 255);
    }

    button(c, l.prev_x, l.btn_y, l.btn, l.btn, "", t.card, t.text, fs);
    tri(c, l.prev_x + l.btn / 2 - S(1), l.btn_y + l.btn / 2, S(6), -1, t.text);
    c.FillRect(l.prev_x + l.btn / 2 - S(8), l.btn_y + l.btn / 2 - S(6), S(2), S(12), t.text);
    button(c, l.play_x, l.btn_y, l.btn, l.btn, "", t.accent, t.accent_ink, fs);
    if (g_playing && !g_paused) {
        c.FillRect(l.play_x + l.btn / 2 - S(6), l.btn_y + l.btn / 2 - S(7), S(4), S(14), t.accent_ink);
        c.FillRect(l.play_x + l.btn / 2 + S(2), l.btn_y + l.btn / 2 - S(7), S(4), S(14), t.accent_ink);
    } else tri(c, l.play_x + l.btn / 2 + S(1), l.btn_y + l.btn / 2, S(8), 1, t.accent_ink);
    button(c, l.next_x, l.btn_y, l.btn, l.btn, "", t.card, t.text, fs);
    tri(c, l.next_x + l.btn / 2, l.btn_y + l.btn / 2, S(6), 1, t.text);
    c.FillRect(l.next_x + l.btn / 2 + S(6), l.btn_y + l.btn / 2 - S(6), S(2), S(12), t.text);

    int vy = l.btn_y + l.btn / 2 - S(2);
    c.Text(l.vol_x - S(34), vy - S(6), kui::Face::Sans, fs, "Vol", t.text2);
    c.RoundRect(l.vol_x, vy, l.vol_w, S(4), S(2), t.line, 255);
    c.RoundRect(l.vol_x, vy, l.vol_w * g_vol / 100, S(4), S(2), t.accent, 255);
    c.Circle(l.vol_x + l.vol_w * g_vol / 100, vy + S(2), S(5), t.accent, 255);

    g_drawn_s = (uint32_t)(pos / 1000);
    (void)w;
}

void MediaPlayerApp::OnTick(kui::Window& w, uint32_t now_ms) {
#ifdef KUI_BACKEND_WAYLAND
    // not while a video runs: the probe would take cpu from it
    if (!g_video) {
        if (pump_lengths()) w.Invalidate();
        if (!MpVideo::LengthBusy() && pump_thumbs()) w.Invalidate();
        if (MpVideo::LengthBusy() || MpVideo::ThumbBusy()) w.RequestFrameAt(now_ms + 30);
    }
    if (g_video && g_playing) {
        MpVideo::Drain();   // or the readable wake spins the loop until the next frame is drawn
        MpAudio::Pump();
        if (g_has_sound && MpAudio::Error()[0]) { g_has_sound = false; scpy(g_status, "No sound. ", sizeof(g_status)); scat(g_status, MpAudio::Error(), sizeof(g_status)); MpAudio::Stop(); }
        if (MpVideo::Failed()) { video_stop(); MpAudio::Stop(); g_playing = false; cannot(g_cur, "The video could not be decoded."); if (w.Fullscreen()) w.SetFullscreen(false); return; }
        int clock = video_clock();
        if (now_ms - g_stat_t >= 5000) {
            uint32_t shown = 0, dropped = 0;
            MpVideo::Stats(&shown, &dropped);
            MpVideo::Cost co;
            MpVideo::Costs(&co);
            fprintf(stderr, "[media] video t=%d shown=%u dropped=%u av_ms=%d convert_us=%u draws=%u lag_ms=%d\n", clock, shown, dropped,
                    g_has_sound && MpAudio::Active() ? clock - MpAudio::PositionMs() : 0, co.convert_n ? co.convert_us / co.convert_n : 0, g_draws, MpVideo::LagMs(clock));
            fprintf(stderr, "[media] per frame: convert %u us (%u), decoder to player %u us (%u), sound ahead %d ms\n",
                    co.convert_n ? co.convert_us / co.convert_n : 0, co.convert_n, co.frames_in ? co.pipe_us / co.frames_in : 0, co.frames_in, 0);
            g_draws = 0;
            g_stat_t = now_ms;
        }
        // behind the sound after a few seconds: start again from here with a smaller picture.
        // both sides restart: restarting the decoder alone left a black window and no sound.
        if (!g_paused && g_first_frame && clock - g_start_clock > 4000 && MpVideo::LagMs(clock) > 700) {
            if (g_budget > 30000000) {
                g_budget /= 2;
                fprintf(stderr, "[media] picture behind by %d ms, smaller from here\n", MpVideo::LagMs(clock));
                play_index(g_cur, clock > 1000 ? clock / 1000 : 1);   // never 0: that resets the size
                return;
            }
            scpy(g_status, "Too heavy to play smoothly on this machine.", sizeof(g_status));
        }
        if (MpVideo::Ended() && (!g_has_sound || MpAudio::Finished() || (g_info.dur_ms && clock > g_info.dur_ms + 500))) {
            uint32_t shown = 0, dropped = 0;
            MpVideo::Stats(&shown, &dropped);
            fprintf(stderr, "[media] video end shown=%u dropped=%u\n", shown, dropped);
            if (g_cur + 1 < g_count && is_video(g_list[g_cur + 1].path)) play_index(g_cur + 1);
            else { Stop(); if (w.Fullscreen()) w.SetFullscreen(false); w.Invalidate(); }
            return;
        }
        if (!g_paused || !g_first_frame) {
            w.Invalidate();
            w.RequestFrameAt(now_ms + (uint32_t)MpVideo::NextDueMs(clock));
        }
        return;
    }
#endif
    if (!g_playing) return;
    MpAudio::Pump();
    if (MpAudio::Error()[0]) {
        g_playing = false;
        fail(g_cur);
        w.Invalidate();
        return;
    }
    if (MpAudio::Finished()) {
#ifdef KUI_BACKEND_WAYLAND
        fprintf(stderr, "[media] ended at %d ms (%u ms)\n", MpAudio::PositionMs(), now_ms);
#endif
        if (g_cur + 1 < g_count) play_index(g_cur + 1);
        else { Stop(); w.Invalidate(); }
        return;
    }
    if (!g_paused) {
        // the clock and the bar move once a second; the stream needs feeding more often
        if ((uint32_t)(MpAudio::PositionMs() / 1000) != g_drawn_s) w.Invalidate();
        w.RequestFrameAt(now_ms + 100);
    }
}

bool MediaPlayerApp::OnEvent(kui::Window& w, const kui::Event& e) {
    Layout l = layout(w.ContentSize().w, w.ContentSize().h);
    auto in = [&](int x, int y, int bw, int bh) { return e.x >= x && e.x < x + bw && e.y >= y && e.y < y + bh; };
    auto pct = [&](int x, int bw) { int v = (e.x - x) * 100 / (bw > 0 ? bw : 1); return v < 0 ? 0 : v > 100 ? 100 : v; };
#ifdef KUI_BACKEND_WAYLAND
    if (g_video && g_playing) {
        bool full = w.Fullscreen();
        int cw = w.ContentSize().w, ch = w.ContentSize().h;
        VBar b = vbar(cw, ch, full);
        if (e.type == kui::EventType::PointerMove || e.type == kui::EventType::Click || e.type == kui::EventType::KeyDown) g_ui_t = kui::NowMs();
        if (e.type == kui::EventType::Click) {
            if (b.on && e.y >= b.y) {
                if (e.x < b.play_x - S(8)) { Stop(); if (full) w.SetFullscreen(false); }
                else if (e.x < b.seek_x - S(48)) TogglePlayback();
                else if (e.x >= b.seek_x - S(6) && e.x < b.seek_x + b.seek_w + S(6)) { g_drag = 1; g_drag_pct = pct(b.seek_x, b.seek_w); }
                else if (e.x >= b.vol_x - S(6) && e.x < b.vol_x + b.vol_w + S(6)) { g_drag = 2; SetVolume(pct(b.vol_x, b.vol_w)); }
                else if (e.x >= b.full_x) w.SetFullscreen(!full);
            } else if (e.clicks >= 2) w.SetFullscreen(!full);
            else TogglePlayback();
            w.Invalidate();
            return true;
        }
        if (e.type == kui::EventType::PointerMove && g_drag == 2) SetVolume(pct(b.vol_x, b.vol_w));
        if (e.type == kui::EventType::PointerMove && g_drag == 1) g_drag_pct = pct(b.seek_x, b.seek_w);
        if (e.type == kui::EventType::PointerUp) { if (g_drag == 1) Seek(g_drag_pct); g_drag = 0; }
        if (e.type == kui::EventType::PointerMove || e.type == kui::EventType::PointerUp) { w.Invalidate(); return true; }
        if (e.type == kui::EventType::KeyDown) {
            if (e.mods & (kui::M_CTRL | kui::M_ALT | kui::M_SUPER)) return false;
            int k = e.text[0] ? (unsigned char)e.text[0] : e.key;
            if (k == ' ') TogglePlayback();
            else if (k == 'f' || k == 'F') w.SetFullscreen(!full);
            else if (e.key == kui::K_ESC) { if (full) w.SetFullscreen(false); else Stop(); }
            else if (e.key == kui::K_LEFT || e.key == kui::K_RIGHT) {
                int to = video_clock() / 1000 + (e.key == kui::K_LEFT ? -10 : 10);
                play_index(g_cur, to > 0 ? to : 0);
            } else if (e.key == kui::K_UP) SetVolume(g_vol + 5);
            else if (e.key == kui::K_DOWN) SetVolume(g_vol - 5);
            else if (k == 'n') Next();
            else if (k == 'p') Previous();
            else if (k == 's') Stop();
            else return false;
            w.Invalidate();
            return true;
        }
        return false;
    }
#endif
    switch (e.type) {
    case kui::EventType::Click: {
        if (g_folder_view && in(l.link_x, S(13), l.link_w, S(28))) {
            g_folder_view = false;
            reload(nullptr);
        } else if (e.y >= l.list_y && e.y < l.list_y + l.rows * l.row_h) {
            int i = g_scroll + (e.y - l.list_y) / l.row_h;
            if (i < g_count) { g_sel = i; if (e.clicks >= 2) play_index(i); }
        } else if (in(l.seek_x - S(6), l.seek_y - S(8), l.seek_w + S(12), S(20))) {
            if (g_playing && duration()) { g_drag = 1; g_drag_pct = pct(l.seek_x, l.seek_w); }
        } else if (in(l.vol_x - S(6), l.btn_y, l.vol_w + S(12), l.btn)) {
            g_drag = 2; SetVolume(pct(l.vol_x, l.vol_w));
        } else if (in(l.prev_x, l.btn_y, l.btn, l.btn)) Previous();
        else if (in(l.next_x, l.btn_y, l.btn, l.btn)) Next();
        else if (in(l.play_x, l.btn_y, l.btn, l.btn)) { if (g_playing) TogglePlayback(); else play_index(g_sel); }
        w.Invalidate();
        return true;
    }
    case kui::EventType::PointerMove:
        if (g_drag == 1) { g_drag_pct = pct(l.seek_x, l.seek_w); w.Invalidate(); return true; }
        if (g_drag == 2) { SetVolume(pct(l.vol_x, l.vol_w)); w.Invalidate(); return true; }
        return false;
    case kui::EventType::PointerUp:
        if (g_drag == 1) Seek(g_drag_pct);
        g_drag = 0;
        w.Invalidate();
        return false;
    case kui::EventType::KeyDown: {
        if (e.mods & (kui::M_CTRL | kui::M_ALT | kui::M_SUPER)) return false;
        int k = e.text[0] ? (unsigned char)e.text[0] : e.key;
        if (k == kui::K_ENTER || k == '\r') play_index(g_sel);
        else if (k == ' ') { if (g_playing) TogglePlayback(); else play_index(g_sel); }
        else if (e.key == kui::K_UP && g_sel > 0) g_sel--;
        else if (e.key == kui::K_DOWN && g_sel + 1 < g_count) g_sel++;
        else if ((e.key == kui::K_LEFT || e.key == kui::K_RIGHT) && g_playing && MpAudio::DurationMs()) {
            int to = MpAudio::PositionMs() / 1000 + (e.key == kui::K_LEFT ? -10 : 10);
            play_index(g_cur, to > 0 ? to : 0);
        } else if (k == 'n') Next();
        else if (k == 'p') Previous();
        else if (k == 's') Stop();
        else return false;
        if (g_sel < g_scroll) g_scroll = g_sel;
        if (g_sel >= g_scroll + l.rows) g_scroll = g_sel - l.rows + 1;
        w.Invalidate();
        return true;
    }
    case kui::EventType::Scroll:
        if (e.finger && !e.scroll_steps) return false;   // the pad: a notch is not full yet
        g_scroll -= e.scroll_steps ? e.scroll_steps : (e.dy > 0 ? 1 : -1);   // up is positive, the list ran backwards
        w.Invalidate();
        return true;
    case kui::EventType::Focus:
        // files copied in while the window was behind show up
        reload(g_sel < g_count ? g_list[g_sel].path : nullptr);
        w.Invalidate();
        return true;
    default:
        return false;
    }
}

void MediaPlayerApp::Play() {
    if (g_playing && g_paused) {
#ifdef KUI_BACKEND_WAYLAND
        g_clock_t0 = kui::NowMs();
#endif
        g_paused = false; MpAudio::Pause(false); if (g_win) g_win->RequestAnimationFrame(); repaint(); }
    else if (!g_playing) play_index(g_cur >= 0 ? g_cur : g_sel);
}
void MediaPlayerApp::Pause() {
    if (!g_playing || g_paused) return;
#ifdef KUI_BACKEND_WAYLAND
    if (g_video) g_clock_base = video_clock();
#endif
    g_paused = true;
    MpAudio::Pause(true);
    repaint();
}
void MediaPlayerApp::Stop() {
#ifdef KUI_BACKEND_WAYLAND
    video_stop();
#endif
    MpAudio::Stop();
    g_playing = g_paused = false;
    repaint();
}
void MediaPlayerApp::Next() { if (g_count) play_index((g_cur < 0 ? g_sel : g_cur + 1) % g_count); }
void MediaPlayerApp::Previous() { if (g_count) play_index((g_cur <= 0 ? g_count : g_cur) - 1); }
void MediaPlayerApp::Seek(int p) {
    if (g_playing && duration()) play_index(g_cur, (int)((int64_t)duration() * p / 100 / 1000));
}
void MediaPlayerApp::SetVolume(int v) {
    g_vol = v < 0 ? 0 : v > 100 ? 100 : v;
    MpAudio::SetMasterVolume(g_vol);
}
int  MediaPlayerApp::GetVolume() { return g_vol; }
bool MediaPlayerApp::NowPlayingActive() { return g_playing && g_cur >= 0 && g_cur < g_count; }
const char* MediaPlayerApp::NowPlayingTitle() { return NowPlayingActive() ? g_list[g_cur].name : ""; }
int  MediaPlayerApp::NowPlayingProgress() {
    int d = NowPlayingActive() ? MpAudio::DurationMs() : 0;
    int p = d ? (int)((int64_t)MpAudio::PositionMs() * 100 / d) : 0;
    return p > 100 ? 100 : p;
}
bool MediaPlayerApp::IsPlayingNow() { return g_playing && !g_paused; }
bool MediaPlayerApp::IsPausedNow() { return g_paused; }
void MediaPlayerApp::TogglePlayback() { if (g_paused || !g_playing) Play(); else Pause(); }

void MediaPlayerApp::WindowGone(kui::Window* who) {
    if (g_win != who && g_win != nullptr) return;
#ifdef KUI_BACKEND_WAYLAND
    video_stop();
#endif
    MpAudio::Stop();
    g_playing = g_paused = false;
    g_cur = -1; g_drag = 0;
    g_win = nullptr;
    win_id = -1;
}

void MediaPlayerApp::Close() {
    Stop();
    if (g_win) { kui::Window* w = g_win; g_win = nullptr; w->Close(); }
    win_id = -1;
}

bool MediaPlayerApp::IsOpen() { return win_id >= 0; }

namespace {
struct MpWindow : kui::AppHandler {
    kui::Window* self = nullptr;
    void OnCreate(kui::Window& w) override { self = &w; g_win = &w; MediaPlayerApp::win_id = 1; }
    void OnFrame(kui::Window& w, kui::Canvas& c, uint32_t now) override { MediaPlayerApp::OnFrame(w, c, now); }
    bool OnEvent(kui::Window& w, const kui::Event& e) override { return MediaPlayerApp::OnEvent(w, e); }
    void OnTick(kui::Window& w, uint32_t now) override;
    ~MpWindow() override { MediaPlayerApp::WindowGone(self); }
};
kui::AppHandler* MakePlayerWindow() { return new MpWindow; }
const kui::WindowSpec kPlayerSpec = {
    "Media Player", "mediaplayer", 720, 520, 420, 320, -1, -1, true, true, 0, -1
};
}  // namespace

#if defined(KUI_BACKEND_WAYLAND)

// one player: a second start hands its file to the running one, so two never play at once
namespace {
const char* const kSock = "/tmp/kurono-media.sock";
int g_listen = -1;

bool hand_over(const char* path) {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;
    struct sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    scpy(a.sun_path, kSock, sizeof(a.sun_path));
    bool ok = connect(s, (struct sockaddr*)&a, sizeof(a)) == 0 && write(s, path, (size_t)slen(path) + 1) > 0;
    close(s);
    return ok;
}

void listen_for_files() {
    g_listen = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (g_listen < 0) return;
    struct sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    scpy(a.sun_path, kSock, sizeof(a.sun_path));
    unlink(kSock);
    if (bind(g_listen, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(g_listen, 4) != 0) { close(g_listen); g_listen = -1; return; }
    kui::WatchFd(g_listen, true);
}

void take_files() {
    if (g_listen < 0) return;
    int c = accept4(g_listen, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) return;
    char path[256];
    int n = 0;
    while (n < (int)sizeof(path) - 1) {
        ssize_t r = read(c, path + n, sizeof(path) - 1 - (size_t)n);
        if (r <= 0) break;
        n += (int)r;
        if (!path[n - 1]) break;
    }
    path[n] = 0;
    close(c);
    if (seq(path, "playpause")) { MediaPlayerApp::TogglePlayback(); if (g_win) g_win->Invalidate(); return; }
    if (path[0] == '/') { open_path(path); if (g_win) { g_win->Raise(); g_win->Invalidate(); } }
}
}  // namespace

void MpWindow::OnTick(kui::Window& w, uint32_t now) { take_files(); MediaPlayerApp::OnTick(w, now); }

int main(int argc, char** argv) {
    const char* arg = argc > 1 && argv[1] && argv[1][0] ? argv[1] : nullptr;
    if (arg && (ends(arg, ".kvid") || ends(arg, ".kvd"))) { kui::Launch::App("denji", arg); return 0; }
    if (arg && hand_over(arg)) return 0;
    signal(SIGPIPE, SIG_IGN);   // a decoder or a server that went away is an error to handle, not the end
    listen_for_files();
    reload(nullptr);
    if (arg) open_path(arg);
    return kui::Run(kPlayerSpec, MakePlayerWindow);
}

void MediaPlayerApp::Open() {}
void MediaPlayerApp::Open(const char* file_path) { open_path(file_path); }

#else

void MpWindow::OnTick(kui::Window& w, uint32_t now) { MediaPlayerApp::OnTick(w, now); }

KUI_APP(mediaplayer, kPlayerSpec, MakePlayerWindow)

void MediaPlayerApp::Open() {
    TaskMem::AppScope _tms(TaskMem::APP_MEDIA);
    if (win_id >= 0) return;
    MP_APPLOG("open", nullptr);
    g_folder_view = false;
    reload(nullptr);
    win_id = 1;   // claimed now so a second open cannot race the window coming up
    if (kui_launch_mediaplayer() != 0 && !g_win) win_id = -1;
}

void MediaPlayerApp::Open(const char* file_path) {
    TaskMem::AppScope _tms(TaskMem::APP_MEDIA);
    if (file_path && is_video(file_path) && DenjiApp::OpenFile(file_path)) return;
    Open();
    open_path(file_path);
}

#endif

// end of file.
