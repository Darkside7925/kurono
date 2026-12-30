//  kurono os - settings module: account
//  the person signed in: the picture and the ways to change it (kurono's own ones, an initial on a colour, a picture
//  file placed under the frame), the password, the other accounts and adding one. UserManager validates, hashes and
//  persists. who may approve what is on the privacy page.
#include "system_settings.h"
#include "settings_kit.h"
#include "settings_avatar.h"
#include <string.h>
#include "../kui/kui.h"
#include "../ui/avatar_art.h"
#include "../system/user_mgmt.h"
#if defined(KUI_BACKEND_WAYLAND)
#include "../kui/kui_image.h"
#include <pthread.h>
#endif

using namespace SettingsUI;
using SKit::C;

static char s_new_user[32];
static char s_new_pass[48];
static char s_msg[64];
static bool s_msg_ok = false;
static bool s_adding = false;
static int  s_open_user = -1;     // account row showing its options
static bool s_pw_change = false;  // the change password fields are open
static char s_pw_old[48], s_pw_new[48], s_pw_again[48];
static char s_pw_msg[64];
static bool s_pw_ok = false;
static char s_name[48];           // what the field holds while it is written
static bool s_name_open = false; static char s_name_msg[64];
static char s_pic_msg[64];        // why a picture was not taken

static void pw_clear(){
    for(int i = 0; i < 48; i++){ s_pw_old[i] = 0; s_pw_new[i] = 0; s_pw_again[i] = 0; }
}

// verdict: 1 changed, 0 the service refused (old password wrong), -1 no answer came back
void SettingsSecurityPasswordResult(int verdict){
    if(verdict > 0) StrCpy(s_pw_msg, "Password changed", 64);
    else if(verdict == 0) StrCpy(s_pw_msg, "The current password is not right", 64);
    else StrCpy(s_pw_msg, "No answer from the system. The password may be unchanged", 64);
    s_pw_ok = verdict > 0;
    s_pw_change = false;
    pw_clear();
}

void SettingsSecurityAdminResult(const char* username, bool admin, bool ok){
    int n = UserManager::GetUserCount();
    if(n > UserManager::MAX_USERS) n = UserManager::MAX_USERS;
    for(int i = 0; i < n; i++){
        User& u = UserManager::users[i];
        if(u.username[0] && !strcmp(u.username, username)){
            u.is_admin = ok ? admin : !admin;
            break;
        }
    }
    if(!ok){
        StrCpy(s_msg, "Could not change the account", 64);   // the last administrator is refused before the request goes out
        s_msg_ok = false;
    } else s_msg[0] = 0;
}
void SettingsUserPictureResult(int verdict){
    if(verdict <= 0) StrCpy(s_pic_msg, "The picture could not be saved", 64);
}

static void choose(int id, const char* file){
    s_pic_msg[0] = 0;
    if(!UserManager::SetPicture(UserManager::GetCurrentUsername(), id, file)) StrCpy(s_pic_msg, "The picture could not be saved", 64);
}

//  a picture of the person's own
#if defined(KUI_BACKEND_WAYLAND)
// the files are decoded on a thread of their own, one at a time: a photo takes a while and may be broken or huge
// (kui_image checks size and type before any decoder runs). the page only ever sees finished small pictures.
struct File { char path[160]; char name[48]; uint32_t* thumb; int state; };       // 0 waiting, 1 shown, 2 cannot be read
static const int THUMB = 88, FILES = 40, VIEW = 300;
static File  s_file[FILES];
static int   s_files = 0;
static int   s_job = -1;               // the file wanted large, -1 none
static bool  s_run = false, s_list = false, s_scan = false, s_thread = false;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_wait = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_wake = PTHREAD_COND_INITIALIZER;
static kui::img::Image s_big;          // the one being placed, at most 1024 a side
static int   s_big_state = 0;          // 0 none, 1 loading, 2 here, 3 cannot be read
static float s_zoom = 1.0f, s_cx = 0.5f, s_cy = 0.5f;
static uint32_t* s_view = nullptr;

static bool is_picture(const char* n){
    int l = StrLen(n);
    auto ends = [&](const char* e){ int k = StrLen(e); if(l <= k) return false; for(int i = 0; i < k; i++){ char c = n[l - k + i]; if(c >= 'A' && c <= 'Z') c = (char)(c + 32); if(c != e[i]) return false; } return true; };
    return ends(".png") || ends(".jpg") || ends(".jpeg");
}
static void scan(){
    static kui::DirEntry e[256];
    static const char* const dirs[4] = { "/home/user/Pictures", "/home/user/Downloads", "/home/user/Desktop", "/home/user" };
    for(int d = 0; d < 4; d++){
        int n = kui::Fs::ListDir(dirs[d], e, 256);
        for(int i = 0; i < n && s_files < FILES; i++){
            if(e[i].dir || e[i].name[0] == '.' || !is_picture(e[i].name)) continue;
            File& f = s_file[s_files];
            StrCpy(f.path, dirs[d], 160); StrApp(f.path, "/", 160); StrApp(f.path, e[i].name, 160);
            bool known = false;
            for(int k = 0; k < s_files; k++) if(!strcmp(s_file[k].path, f.path)) known = true;
            if(known) continue;
            StrCpy(f.name, e[i].name, 48); f.state = 0; f.thumb = nullptr;
            __atomic_store_n(&s_files, s_files + 1, __ATOMIC_RELEASE);
        }
    }
}
static void nudge(){ pthread_mutex_lock(&s_wait); pthread_cond_signal(&s_wake); pthread_mutex_unlock(&s_wait); }
static void* reader(void*){
    for(;;){
        if(__atomic_exchange_n(&s_scan, false, __ATOMIC_ACQ_REL)) scan();
        int big = __atomic_exchange_n(&s_job, -1, __ATOMIC_ACQ_REL);
        if(big >= 0){
            kui::img::Image im = {}, small = {};
            bool ok = kui::img::LoadFile(s_file[big].path, &im) && im.w >= 16 && im.h >= 16;
            if(ok && (im.w > 1024 || im.h > 1024)){
                int w = im.w > im.h ? 1024 : im.w * 1024 / im.h, h = im.w > im.h ? im.h * 1024 / im.w : 1024;
                ok = kui::img::Resize(im, w < 16 ? 16 : w, h < 16 ? 16 : h, &small);
                kui::img::Free(&im); im = small;
            }
            pthread_mutex_lock(&s_lock);
            kui::img::Free(&s_big);
            if(ok) s_big = im; else kui::img::Free(&im);
            s_zoom = 1.0f; s_cx = s_cy = 0.5f;
            s_big_state = ok ? 2 : 3;
            pthread_mutex_unlock(&s_lock);
            continue;
        }
        int next = -1;
        if(__atomic_load_n(&s_run, __ATOMIC_ACQUIRE))
            for(int i = 0; i < s_files; i++) if(!__atomic_load_n(&s_file[i].state, __ATOMIC_ACQUIRE)){ next = i; break; }
        if(next < 0){
            pthread_mutex_lock(&s_wait);
            if(!s_scan && s_job < 0) pthread_cond_wait(&s_wake, &s_wait);
            pthread_mutex_unlock(&s_wait);
            continue;
        }
        kui::img::Image im = {};
        uint32_t* th = nullptr;
        if(kui::img::LoadFile(s_file[next].path, &im) && im.w >= 16 && im.h >= 16){
            // the middle square, small
            const int s = im.w < im.h ? im.w : im.h, ox = (im.w - s) / 2, oy = (im.h - s) / 2;
            uint32_t* sq = (uint32_t*)kui::Alloc((size_t)s * (size_t)s * 4u);
            th = (uint32_t*)kui::Alloc((size_t)THUMB * THUMB * 4u);
            if(sq && th){
                for(int y = 0; y < s; y++) for(int x = 0; x < s; x++){
                    uint32_t c = im.px[(y + oy) * im.w + x + ox], a = c >> 24;
                    sq[y * s + x] = a == 255 ? c : Mix(0xFFB8B8B8u, c, (int)a);
                }
                AvatarArt::Scale(sq, s, th, THUMB);
            } else { if(th) kui::Free(th); th = nullptr; }
            if(sq) kui::Free(sq);
        }
        kui::img::Free(&im);
        s_file[next].thumb = th;
        __atomic_store_n(&s_file[next].state, th ? 1 : 2, __ATOMIC_RELEASE);
    }
    return nullptr;
}
static void open_files(){
    s_list = true; s_big_state = 0; s_pic_msg[0] = 0;
    __atomic_store_n(&s_run, true, __ATOMIC_RELEASE);
    __atomic_store_n(&s_scan, true, __ATOMIC_RELEASE);
    if(!s_thread){
        pthread_t t;
        if(pthread_create(&t, nullptr, reader, nullptr) != 0){ s_run = false; s_list = false; return; }
        pthread_detach(t);
        s_thread = true;
    } else nudge();
}
static void close_files(){
    s_list = false; s_big_state = 0;
    __atomic_store_n(&s_run, false, __ATOMIC_RELEASE);
}

// n x n of what is under the frame. soft = the parts outside the round are shown faded
static void cut_out(uint32_t* out, int n, bool soft){
    const float side = (float)(s_big.w < s_big.h ? s_big.w : s_big.h) / s_zoom;
    const float x0 = s_cx * (float)s_big.w - side * 0.5f, y0 = s_cy * (float)s_big.h - side * 0.5f, k = side / (float)n;
    const int ss = k > 1.6f ? 3 : 1;
    const uint32_t bg = T().bg;
    const float R = (float)n * 0.5f, rad = (float)UserPic::Radius(n);
    const bool round = rad >= R - 1.0f;
    for(int j = 0; j < n; j++) for(int i = 0; i < n; i++){
        float r = 0, g = 0, b = 0;
        for(int v = 0; v < ss; v++) for(int u = 0; u < ss; u++){
            float fx = x0 + ((float)i + ((float)u + 0.5f) / (float)ss) * k - 0.5f, fy = y0 + ((float)j + ((float)v + 0.5f) / (float)ss) * k - 0.5f;
            if(fx < 0) fx = 0;
            if(fy < 0) fy = 0;
            if(fx > (float)(s_big.w - 1)) fx = (float)(s_big.w - 1);
            if(fy > (float)(s_big.h - 1)) fy = (float)(s_big.h - 1);
            int ix = (int)fx, iy = (int)fy, jx = ix + 1 < s_big.w ? ix + 1 : ix, jy = iy + 1 < s_big.h ? iy + 1 : iy;
            float tx = fx - (float)ix, ty = fy - (float)iy;
            const uint32_t p[4] = { s_big.px[iy * s_big.w + ix], s_big.px[iy * s_big.w + jx], s_big.px[jy * s_big.w + ix], s_big.px[jy * s_big.w + jx] };
            const float q[4] = { (1 - tx) * (1 - ty), tx * (1 - ty), (1 - tx) * ty, tx * ty };
            for(int m = 0; m < 4; m++){
                float a = (float)(p[m] >> 24) / 255.0f, h = 184.0f * (1.0f - a);     // a see-through part shows light grey
                r += q[m] * ((float)((p[m] >> 16) & 255) * a + h); g += q[m] * ((float)((p[m] >> 8) & 255) * a + h); b += q[m] * ((float)(p[m] & 255) * a + h);
            }
        }
        const float d = (float)(ss * ss);
        uint32_t c = 0xFF000000u | ((uint32_t)(r / d) << 16) | ((uint32_t)(g / d) << 8) | (uint32_t)(b / d);
        if(soft && round){
            float dx = (float)i + 0.5f - R, dy = (float)j + 0.5f - R, o = __builtin_sqrtf(dx * dx + dy * dy) - (R - 2.0f);
            if(o > 0) c = Mix(c, bg, (int)(175.0f * (o > 1 ? 1.0f : o)));
        }
        out[j * n + i] = c;
    }
}
static void keep_inside(){
    const float s = (float)(s_big.w < s_big.h ? s_big.w : s_big.h) / s_zoom, hx = s * 0.5f / (float)s_big.w, hy = s * 0.5f / (float)s_big.h;
    if(s_cx < hx) s_cx = hx;
    if(s_cx > 1 - hx) s_cx = 1 - hx;
    if(s_cy < hy) s_cy = hy;
    if(s_cy > 1 - hy) s_cy = 1 - hy;
}
static void use_cut(){
    const int n = AvatarArt::KAV_SIDE;
    uint32_t* f = (uint32_t*)kui::Alloc((size_t)AvatarArt::KAV_BYTES);
    if(!f){ StrCpy(s_pic_msg, "Not enough memory for the picture", 64); return; }
    f[0] = AvatarArt::KAV_MAGIC; f[1] = (uint32_t)n; f[2] = (uint32_t)n; f[3] = 0;
    cut_out(f + 4, n, false);
    static const char* const path = "/home/user/.cache/kurono-picture.kav";
    kui::Fs::Mkdirs("/home/user/.cache");
    if(kui::Fs::WriteFile(path, f, AvatarArt::KAV_BYTES)){ UserPic::SetOwn(f + 4); choose(-1, path); }
    else StrCpy(s_pic_msg, "The picture could not be written", 64);
    kui::Free(f);
    close_files();
}

static void place_picture(){
    if(s_big_state == 1){ Info("Picture", "Opening"); if(Drawing()) C.animating = true; return; }
    if(s_big_state == 3){ Info("Picture", "This file cannot be shown. It may be damaged or too large.", nullptr, T().danger); return; }
    Rect r = Custom(VIEW + 24, false);
    pthread_mutex_lock(&s_lock);
    if(s_big.px){
        if(r.w){
            const int x = r.x, y = r.y + 12;
            Act a = Zone("place", x, y, VIEW, VIEW);
            static float gx, gy;
            const float side = (float)(s_big.w < s_big.h ? s_big.w : s_big.h) / s_zoom, k = side / (float)VIEW;
            if(a.press){ gx = s_cx + (float)a.mx * k / (float)s_big.w; gy = s_cy + (float)a.my * k / (float)s_big.h; }
            if(a.drag){ s_cx = gx - (float)a.mx * k / (float)s_big.w; s_cy = gy - (float)a.my * k / (float)s_big.h; keep_inside(); Took(false); }
            if(a.key){
                const float st = side * 0.04f;
                bool used = true;
                if(a.key == SKit::K_LEFT) s_cx -= st / (float)s_big.w; else if(a.key == SKit::K_RIGHT) s_cx += st / (float)s_big.w;
                else if(a.key == SKit::K_UP) s_cy -= st / (float)s_big.h; else if(a.key == SKit::K_DOWN) s_cy += st / (float)s_big.h; else used = false;
                if(used){ keep_inside(); Took(true); }
            }
            if(Drawing()){
                if(!s_view) s_view = (uint32_t*)kui::Alloc((size_t)VIEW * VIEW * 4u);
                if(s_view){ cut_out(s_view, VIEW, true); Image(s_view, VIEW, VIEW, x, y, 255, SKit::L().r); }
                Ring(a, x, y, VIEW, VIEW, SKit::L().r);
                const int sx = x + VIEW + 28;
                if(r.w - VIEW > 120){
                    static uint32_t small[72 * 72];
                    cut_out(small, 72, false);
                    Image(small, 72, 72, sx, y, 255, UserPic::Radius(72));
                    SKit::Paragraph(sx, y + 88, 12.5f, "Move the picture until it sits right.", T().text2, r.x + r.w - sx, 17, 0, true);
                }
            }
        }
        int z = (int)(s_zoom * 100.0f + 0.5f); char b[12]; IntToStr(z, b, 12); StrApp(b, "%", 12);
        if(Slider("Zoom", &z, 100, 400, 5, b)){ s_zoom = (float)z / 100.0f; keep_inside(); }
    }
    pthread_mutex_unlock(&s_lock);
    static const char* const t[2] = { "Back", "Use this picture" };
    static const int k[2] = { BTN_SECONDARY, BTN_PRIMARY };
    int hit = Buttons(t, k, 2);
    if(hit == 0) s_big_state = 0;
    if(hit == 1) use_cut();
}
static void file_grid(){
    const int n = __atomic_load_n(&s_files, __ATOMIC_ACQUIRE);
    if(!n){ Info("Pictures", "None in Pictures, Downloads, Desktop or your home folder"); }
    const int gap = 12, per = (C.row_w + gap) / (THUMB + gap) > 0 ? (C.row_w + gap) / (THUMB + gap) : 1, lines = (n + per - 1) / per;
    if(n){
        Rect r = Custom(lines * (THUMB + gap) + 14, false);
        bool waiting = false;
        for(int i = 0; i < n; i++){
            const int x = r.x + (i % per) * (THUMB + gap), y = r.y + 12 + (i / per) * (THUMB + gap);
            const int st = __atomic_load_n(&s_file[i].state, __ATOMIC_ACQUIRE);
            PushId(i);
            Act a = Zone("file", x, y, r.w ? THUMB : 0, THUMB);
            if(a.click && st == 1){ s_big_state = 1; __atomic_store_n(&s_job, i, __ATOMIC_RELEASE); nudge(); }
            if(Drawing() && r.w && y + THUMB > C.view_y && y < C.view_y + C.view_h){
                float hv = Spring(a.id ^ 1u, a.hover ? 1.0f : 0.0f, 0);
                const int R = SKit::L().r < 10 ? SKit::L().r : 10;
                if(st == 1){ float in = Spring(a.id ^ 2u, 1.0f, 0); Image(s_file[i].thumb, THUMB, THUMB, x, y, (int)(255 * in), R); }
                else {
                    FillRound(x, y, THUMB, THUMB, R, T().field);
                    if(st == 2) SKit::Paragraph(x + 8, y + 26, 12.0f, "Cannot be shown", T().text2, THUMB - 16, 15, 0, true);
                }
                if(hv > 0.01f && st == 1) for(int q = 2; q < 4; q++) StrokeRound(x - q, y - q, THUMB + 2 * q, THUMB + 2 * q, R + q, T().accent, (int)(hv * 255));
                Ring(a, x, y, THUMB, THUMB, R);
            }
            if(!st) waiting = true;
            PopId();
        }
        if(waiting && Drawing()) SKit::C.animating = true;
    } else if(Drawing()) kui::NowMs();
    static const char* const t[1] = { "Cancel" };
    if(Buttons(t, nullptr, 1) == 0) close_files();
}
#endif

static void security_on_show(){
    s_new_user[0] = s_new_pass[0] = 0;
    s_msg[0] = 0; s_pic_msg[0] = 0;
    s_adding = false; s_name_open = false; s_name_msg[0] = 0;
    s_open_user = -1;
    s_pw_change = false;
    s_pw_msg[0] = 0;
    pw_clear();
#if defined(KUI_BACKEND_WAYLAND)
    close_files();
#endif
}

// a line of pictures to choose from. returns the one pressed or -1
static int picture_line(const char* key, int first, const char* nm, int size, int sel){
    const int gap = (C.row_w - 8 * size) / 7 < 16 ? (C.row_w - 8 * size) / 7 : 16;
    Rect r = Custom(size + 20, false);
    int hit = -1;
    for(int i = 0; i < 8; i++){
        const int id = first + i, x = r.x + 2 + i * (size + gap), y = r.y + 12;
        PushId(id);
        Act a = Zone(key, x, y, r.w ? size : 0, size);
        if(a.click) hit = id;
        if(Drawing() && r.w){
            float hv = Spring(a.id ^ 1u, a.hover ? 1.0f : 0.0f, 0), s = Spring(a.id ^ 2u, sel == id ? 1.0f : 0.0f, 0);
            const int up = (int)(hv * 2.0f + 0.5f), R = UserPic::Radius(size);
            UserPic::DrawId(id, nm, x, y - up, size);
            if(s > 0.02f) for(int q = 3; q < 6; q++) StrokeRound(x - q, y - q - up, size + 2 * q, size + 2 * q, R + q, T().text, (int)((s > 1 ? 1 : s) * (q == 3 ? 150 : 255)));
            Ring(a, x - 3, y - 3 - up, size + 6, size + 6, R + 3);
        }
        PopId();
    }
    return hit;
}

static void security_build(){
    const char* disp = UserManager::GetCurrentDisplayName();
    const char* uname = UserManager::GetCurrentUsername();
    const int ci = UserManager::GetCurrentUserIndex();
    const bool in = ci >= 0 && ci < UserManager::MAX_USERS && UserManager::users[ci].username[0];
    const bool admin = in && UserManager::users[ci].is_admin;
    const char* nm = (disp && disp[0]) ? disp : ((uname && uname[0]) ? uname : "Guest");
    char buf[64];

    Rect h = Wide(124);
    if(h.w && Drawing()){
        UserPic::Draw(ci, h.x, h.y + 6, 104);
        const int face = SKit::L().title_face >= 3 ? SKit::L().title_face : 1;
        SKit::TextIn(h.x + 132, h.y + 24, 30.0f, nm, T().text, face);
        StrCpy(buf, in ? (admin ? "Administrator" : "Standard user") : "Not signed in", 64);
        Text(h.x + 132, h.y + 66, 14.0f, buf, T().text2);
    }

    if(in){
        const int cur = UserManager::users[ci].avatar_id;
        Group("Picture", "Shown where you sign in and in this window.");
#if defined(KUI_BACKEND_WAYLAND)
        if(s_big_state) place_picture();
        else if(s_list) file_grid();
        else
#endif
        {
            const int size = C.row_w >= 540 ? 54 : (C.row_w - 8 * 8) / 8;
            int hit = picture_line("art", AvatarArt::FIRST, nm, size, cur);
            if(hit < 0) hit = picture_line("ini", 0, nm, size, cur);
            else picture_line("ini", 0, nm, size, cur);
            if(hit >= 0) choose(hit, nullptr);
#if defined(KUI_BACKEND_WAYLAND)
            static const char* const t[1] = { "Choose a picture file" };
            if(Buttons(t, nullptr, 1, true) == 0) open_files();
#endif
        }
        if(s_pic_msg[0]) Info("Problem", s_pic_msg, nullptr, T().danger);
        EndGroup();

        Group("Name");
        if(!s_name_open){
            if(Button(nm, "Change")){ s_name_open = true; StrCpy(s_name, nm, 48); s_name_msg[0] = 0; EditNext(); }
        } else {
            bool go = TextField("Name", s_name, 48, "Your name") && Submitted();
            static const char* const t[2] = { "Cancel", "Save" }; static const int k[2] = { BTN_SECONDARY, BTN_PRIMARY };
            int hit = Buttons(t, k, 2);
            if(hit == 0) s_name_open = false;
            if(hit == 1 || go){
                if(UserManager::SetDisplayName(uname, s_name)){ s_name_open = false; s_name_msg[0] = 0; }
                else StrCpy(s_name_msg, "Up to 47 characters, without : [ ] =", 64);
            }
            if(s_name_msg[0]) Info("Problem", s_name_msg, nullptr, T().danger);
        }
        Info("Signs in as", uname);
        EndGroup();

        Group("Password");
        if(!s_pw_change){
            if(Button("Password", "Change")){ s_pw_change = true; s_pw_msg[0] = 0; pw_clear(); EditNext(); }
        } else {
            TextField("Current", s_pw_old, 48, "", FIELD_PASSWORD);
            TextField("New", s_pw_new, 48, "At least 4 characters", FIELD_PASSWORD);
            bool go = TextField("New, again", s_pw_again, 48, "", FIELD_PASSWORD) && Submitted();
            static const char* const t[2] = { "Cancel", "Change password" };
            static const int k[2] = { BTN_SECONDARY, BTN_PRIMARY };
            int hit = Buttons(t, k, 2);
            if(hit == 1) go = true;
            if(hit == 0){ s_pw_change = false; pw_clear(); s_pw_msg[0] = 0; }
            if(go){
                bool same_pw = true;
                for(int i = 0; i < 48; i++){ if(s_pw_new[i] != s_pw_again[i]){ same_pw = false; break; } if(!s_pw_new[i]) break; }
                if(!same_pw){ StrCpy(s_pw_msg, "The new passwords do not match", 64); s_pw_ok = false; }
                else if(StrLen(s_pw_new) < 4){ StrCpy(s_pw_msg, "The new password is too short", 64); s_pw_ok = false; }
#if defined(KUI_BACKEND_WAYLAND)
                else if(UserManager::ChangePassword(uname, s_pw_old, s_pw_new)){
                    StrCpy(s_pw_msg, "Changing password...", 64); s_pw_ok = true; s_pw_change = false;
                } else { StrCpy(s_pw_msg, "The current password is not right", 64); s_pw_ok = false; }
#else
                else if(UserManager::ChangePassword(uname, s_pw_old, s_pw_new)){
                    StrCpy(s_pw_msg, "Password changed", 64); s_pw_ok = true; s_pw_change = false;
                } else { StrCpy(s_pw_msg, "The current password is not right", 64); s_pw_ok = false; }
#endif
                pw_clear();
            }
        }
        if(s_pw_msg[0]) Info(s_pw_ok ? "Done" : "Problem", s_pw_msg, nullptr, s_pw_ok ? T().success : T().danger);
        EndGroup();
    }

    Group("Other people", "Everyone has their own password.");
    int n = UserManager::GetUserCount();
    if(n > UserManager::MAX_USERS) n = UserManager::MAX_USERS;
    for(int i = 0; i < n; i++){
        const User& u = UserManager::users[i];
        if(i == ci) continue;
        PushId(i);
        Rect r = Custom(54);
        Act a = Zone("person", r.x - 10, r.y + 2, r.w ? r.w + 20 : 0, 50, admin);
        if(a.click && admin) s_open_user = (s_open_user == i) ? -1 : i;
        if(Drawing() && r.w){
            float hv = Spring(a.id ^ 1u, a.hover && admin ? 1.0f : 0.0f, 0);
            if(hv > 0.01f) FillRound(r.x - 10, r.y + 2, r.w + 20, 51, SKit::L().r < 12 ? SKit::L().r : 12, T().hover, (int)(hv * 255));
            UserPic::Draw(i, r.x, r.y + 10, 34);
            SKit::TextFit(r.x + 48, r.y + 18, 14.0f, u.display_name[0] ? u.display_name : u.username, T().text, r.w - 220);
            const char* k = u.is_admin ? "Administrator" : "Standard user";
            Text(r.x + r.w - TextWidth(14.0f, k) - (admin ? 22 : 0), r.y + 18, 14.0f, k, T().text2);
            if(admin) Icon(SKit::IC_CHEV_R, r.x + r.w - 14, r.y + 19, 16, T().text2);
            Ring(a, r.x - 8, r.y + 4, r.w + 16, 46, 8);
        }
        // an administrator can open another account to change its kind.
        if(admin && s_open_user == i){
            bool adm = u.is_admin;
            if(Toggle("Administrator", &adm, "Can approve changes for everyone")){
                if(!UserManager::SetAdmin(u.username, adm)){
                    StrCpy(s_msg, "Kurono needs at least one administrator", 64); s_msg_ok = false;
                }
            }
        }
        PopId();
    }
    if(!s_adding){
        if(Button("New account", "Add a person")){ s_adding = true; s_msg[0] = 0; EditNext(); }
    } else {
        TextField("User name", s_new_user, 32, "Letters, digits, - and _");
        bool go = TextField("Password", s_new_pass, 48, "At least 4 characters", FIELD_PASSWORD) && Submitted();
        static const char* const t[2] = { "Cancel", "Create account" };
        static const int k[2] = { BTN_SECONDARY, BTN_PRIMARY };
        int hit = Buttons(t, k, 2);
        if(hit == 1) go = true;
        if(hit == 0){ s_adding = false; s_new_user[0] = s_new_pass[0] = 0; s_msg[0] = 0; }
        if(go){
            if(!UserManager::IsUsernameValid(s_new_user)){ StrCpy(s_msg, "Use 3 to 31 lowercase letters, digits, - or _", 64); s_msg_ok = false; }
            else if(UserManager::IsUsernameTaken(s_new_user)){ StrCpy(s_msg, "That user name is already taken", 64); s_msg_ok = false; }
            else if(StrLen(s_new_pass) < 4){ StrCpy(s_msg, "The password is too short", 64); s_msg_ok = false; }
            else if(UserManager::AddUser(s_new_user, s_new_pass)){
                StrCpy(s_msg, "Created ", 64); StrApp(s_msg, s_new_user, 64);
                s_msg_ok = true; s_adding = false; s_new_user[0] = s_new_pass[0] = 0;
            } else { StrCpy(s_msg, "Could not create the account", 64); s_msg_ok = false; }
        }
    }
    if(s_msg[0]) Info(s_msg_ok ? "Done" : "Problem", s_msg, nullptr, s_msg_ok ? T().success : T().danger);
    EndGroup();
}

extern const SettingsModule g_security_module = {
    "security", "Account", "", security_on_show, nullptr, nullptr, nullptr, security_build
};
// end of file.
