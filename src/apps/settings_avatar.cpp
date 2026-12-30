//  kurono os - settings: the picture of a user
//  built-in pictures are painted at the size they are shown, an own picture comes from the copy the system
//  publishes under /system/share/kurono/faces. both are kept, a frame only copies pixels.
#include "system_settings.h"
#include "settings_kit.h"
#include "settings_avatar.h"
#include "../kui/kui.h"
#include "../ui/avatar_art.h"
#include "../system/user_mgmt.h"

namespace UserPic {

struct Slot { uint32_t key; int size; uint32_t used; uint32_t* px; };
static Slot g_slot[24];
static uint32_t g_clock = 0;
static uint32_t* g_own = nullptr;     // 256 x 256, chosen in this session
static uint32_t g_own_gen = 0;

int Radius(int size){ return SKit::L().ctl == 1 ? size / 16 + 1 : size / 2; }

static Slot* slot(uint32_t key, int size, bool* fresh){
    Slot* old = &g_slot[0];
    for(Slot& s : g_slot){
        if(s.px && s.key == key && s.size == size){ s.used = ++g_clock; *fresh = false; return &s; }
        if(s.used < old->used) old = &s;
    }
    if(old->px) kui::Free(old->px);
    old->px = (uint32_t*)kui::Alloc((size_t)size * (size_t)size * 4u);
    if(!old->px){ old->used = 0; old->key = 0; return nullptr; }
    old->key = key; old->size = size; old->used = ++g_clock;
    *fresh = true;
    return old;
}

static bool load_own(const char* user, uint32_t* out){
    char path[96] = "/system/share/kurono/faces/";
    SettingsUI::StrApp(path, user, 96); SettingsUI::StrApp(path, ".kav", 96);
    uint8_t* b = (uint8_t*)kui::Alloc(AvatarArt::KAV_BYTES + 4);
    if(!b) return false;
    int n = kui::Fs::ReadFile(path, b, AvatarArt::KAV_BYTES + 1);
    bool ok = AvatarArt::KavOk(b, n);
    if(ok) for(int i = 0; i < AvatarArt::KAV_SIDE * AvatarArt::KAV_SIDE; i++) out[i] = ((const uint32_t*)(b + AvatarArt::KAV_HEAD))[i];
    kui::Free(b);
    return ok;
}

void SetOwn(const uint32_t* px){
    const int n = AvatarArt::KAV_SIDE * AvatarArt::KAV_SIDE;
    if(!g_own) g_own = (uint32_t*)kui::Alloc((size_t)n * 4u);
    if(!g_own) return;
    for(int i = 0; i < n; i++) g_own[i] = px[i];
    g_own_gen++;
}

static void initial(int id, const char* name, int x, int y, int size, int alpha){
    using namespace SettingsUI;
    const int r = Radius(size);
    if(r * 2 >= size) Disc((float)x + (float)size * 0.5f, (float)y + (float)size * 0.5f, (float)size * 0.5f, AvatarArt::Colour(id), alpha);
    else FillRound(x, y, size, size, r, AvatarArt::Colour(id), alpha);
    char ini[2] = { (name && name[0]) ? name[0] : '?', 0 };
    if(ini[0] >= 'a' && ini[0] <= 'z') ini[0] = (char)(ini[0] - 32);
    const float px = (float)size * 0.46f;
    const int face = SKit::L().title_face >= 3 ? 3 : 1;
    int tw = SKit::TextW(px, ini, face);
    uint32_t under = SKit::C.under; SKit::C.under = AvatarArt::Colour(id);
    SKit::TextIn(x + (size - tw) / 2, y + (size - (int)(px * 1.24f)) / 2, px, ini, 0xFFFFFFFFu, face);
    SKit::C.under = under;
}

void DrawId(int id, const char* name, int x, int y, int size, int alpha){
    if(size < 8 || size > 256) return;
    if(!AvatarArt::Is(id)){ initial(id < 0 ? 0 : id, name, x, y, size, alpha); return; }
    bool fresh = false;
    Slot* s = slot(0xA0000000u | (uint32_t)id, size, &fresh);
    if(!s) return;
    if(fresh) AvatarArt::Paint(s->px, size, id);
    SettingsUI::Image(s->px, size, size, x, y, alpha, Radius(size));
}

void Draw(int user, int x, int y, int size, int alpha){
    const char* nm = "Guest";
    int id = 0;
    if(user >= 0 && user < UserManager::MAX_USERS && UserManager::users[user].username[0]){
        const User& u = UserManager::users[user];
        nm = u.display_name[0] ? u.display_name : u.username;
        id = u.avatar_id;
        if(id < 0 && size >= 8 && size <= 256){
            bool fresh = false;
            const bool own = g_own && user == UserManager::GetCurrentUserIndex();
            Slot* s = slot(0xB0000000u | ((uint32_t)user << 16) | (own ? g_own_gen & 0xFFFF : 0u), size, &fresh);
            if(s && fresh){
                uint32_t* big = own ? g_own : (uint32_t*)kui::Alloc((size_t)AvatarArt::KAV_SIDE * AvatarArt::KAV_SIDE * 4u);
                bool ok = own || (big && load_own(u.username, big));
                if(ok) AvatarArt::Scale(big, AvatarArt::KAV_SIDE, s->px, size);
                if(!own && big) kui::Free(big);
                if(!ok){ s->key = 0; s->used = 0; s = nullptr; }
            }
            if(s){ SettingsUI::Image(s->px, size, size, x, y, alpha, Radius(size)); return; }
            id = user & 7;
        }
    }
    DrawId(id, nm, x, y, size, alpha);
}

}  // namespace UserPic
// end of file.
