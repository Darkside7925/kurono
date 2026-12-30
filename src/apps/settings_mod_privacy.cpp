//  kurono os - settings module: privacy and security
//  the camera and microphone switches with each program's answer (they live in the kernel, camera.conf, so they also
//  decide whether the camera container may start), and who approves a change: whether anything asks at all, the ksa prompt and the ken level.
#include "system_settings.h"
#include "settings_kit.h"
#include "../linux/video_dev.h"
#include "../linux/mic_privacy.h"
#include "../drivers/graphics.h"
#include "../security/ken.h"
#include "../security/admin.h"
#include "../system/user_mgmt.h"
#include "../system/ui_config.h"

using namespace SettingsUI;

static bool s_cam_on = true;
static bool s_mic_on = true;

// "Ask before changes to the system". off, the kernel puts one question itself (admin-switch in ken.md);
// until the person has answered it the switch stays where it was.
static bool s_ask_wait = false;
#if defined(KUI_BACKEND_WAYLAND)
void SettingsAskResult(int verdict){ (void)verdict; s_ask_wait = false; }
#endif

// the KSA switch
static bool s_ksa_on = true;
static bool s_ksa_asking = false;   // the password row for switching it off is open
static char s_ksa_pw[48];
static char s_ksa_msg[72];
static bool s_ksa_ok = false;

static void privacy_on_show(){
    s_cam_on = VideoDev::Enabled(); s_mic_on = MicPrivacy::Enabled();
    s_ksa_on = KEN::IsKsaEnabled();
    s_ksa_asking = false;
    for(int k = 0; k < 48; k++) s_ksa_pw[k] = 0;
    s_ksa_msg[0] = 0;
}

// one program and its answer: allowed, blocked, or asked every time
template <typename Set> static void program(const char* path, int v, Set set){
    static const char* const a[3] = { "Ask", "Block", "Allow" };
    int sel = v > 0 ? 2 : (v < 0 ? 1 : 0), n = StrLen(path), s = n;
    while(s > 0 && path[s - 1] != '/') s--;
    if(Segmented(path + s, a, 3, &sel, path)) set(sel == 2 ? 1 : (sel == 1 ? -1 : 0));
}

static void privacy_build(){
    Group("Camera", "A program appears here once it has asked.");
    bool on = s_cam_on;
    if(Toggle("Programs may use the camera", &on)){ s_cam_on = on; VideoDev::SetEnabled(on); Graphics::MarkUIDirty(); }
    int n = VideoDev::AppCount();
    for(int i = 0; i < n && i < 24; i++){
        char path[128]; int v = 0;
        if(!VideoDev::AppAt(i, path, (int)sizeof(path), &v)) continue;
        PushId(i); program(path, v, [&](int nv){ VideoDev::SetAppVerdict(path, nv); Graphics::MarkUIDirty(); }); PopId();
    }
    if(n <= 0) Info("Programs", "None has asked yet");
    EndGroup();

    Group("Microphone");
    bool mic = s_mic_on;
    if(Toggle("Programs may use the microphone", &mic)){ s_mic_on = mic; MicPrivacy::SetEnabled(mic); Graphics::MarkUIDirty(); }
    int mn = MicPrivacy::AppCount();
    for(int i = 0; i < mn && i < 24; i++){
        char path[128]; int v = 0;
        if(!MicPrivacy::AppAt(i, path, (int)sizeof(path), &v)) continue;
        PushId(100 + i); program(path, v, [&](int nv){ MicPrivacy::SetAppVerdict(path, nv); Graphics::MarkUIDirty(); }); PopId();
    }
    if(mn <= 0) Info("Programs", "None has asked yet");
    EndGroup();

    Group("Clipboard", "Keeps the last 25 things you copy (Super+V). Held in memory only and cleared on restart. Copies that a program marks as secret are not recorded.");
    {
        bool h = UIConfig::Bool("clipboard.history", true);
        if(Toggle("Clipboard history", &h)){
            UIConfig::SetInt("clipboard.history", h ? 1 : 0, true); UIConfig::Save(); Graphics::MarkUIDirty();
        }
    }
    EndGroup();

    Group("Approval", "A question comes in a prompt of its own that no program can press.");
    const bool flag = !AdminGate::EnforceEnabled(), asking = !flag && AdminGate::AskingOn();
    {
        bool k = asking;
        const char* say = flag ? "Off for this start: the boot option kurono.ken.enforce=0 wins over this switch"
                        : asking ? (s_ask_wait ? "Answer the question on the screen" : "Kurono asks you before anything changes accounts, disks or the system")
                        : "Off: programs you run can change the system, disks and accounts without asking you";
        if(Toggle("Ask before changes to the system", &k, say, flag ? 2 : (asking ? 0 : 1)) && !s_ask_wait){
#if defined(KUI_BACKEND_WAYLAND)
            s_ask_wait = true;   // answered later, SettingsAskResult
            if(!AdminGate::SetAsking(k)) s_ask_wait = false;
#else
            AdminGate::SetAsking(k);
#endif
            Graphics::MarkUIDirty();
        }
    }
    // KSA, the second approval behind amdo. off needs the password (the service
    // checks it through the KEN policy call); on again needs nothing.
    {
        bool k = s_ksa_on;
        if(Toggle("Secure prompt (KSA)", &k, s_ksa_on ? nullptr : "Off for now: your password is enough")){
            if(k){
                char e[72]; e[0] = 0;
                if(KEN::SetKsaEnabled(KEN::GetCurrentSession(), true, nullptr, e, 72)){
                    s_ksa_on = true; s_ksa_asking = false; s_ksa_pw[0] = 0;
                    StrCpy(s_ksa_msg, "The secure prompt is on", 72); s_ksa_ok = true;
                } else { StrCpy(s_ksa_msg, e[0] ? e : "Could not turn it on", 72); s_ksa_ok = false; }
            } else if(!asking){      // nothing asks right now, so this does not want the password either
                char e[72]; e[0] = 0;
                if(KEN::SetKsaEnabled(KEN::GetCurrentSession(), false, "", e, 72)){ s_ksa_on = false; s_ksa_msg[0] = 0; }
                else { StrCpy(s_ksa_msg, e[0] ? e : "Could not turn it off", 72); s_ksa_ok = false; }
            } else { s_ksa_asking = true; s_ksa_pw[0] = 0; s_ksa_msg[0] = 0; EditNext(); }
        }
        if(s_ksa_asking && s_ksa_on && asking){
            bool go = TextField("Your password", s_ksa_pw, 48, "", FIELD_PASSWORD) && Submitted();
            static const char* const t[2] = { "Cancel", "Turn it off" };
            static const int kd[2] = { BTN_SECONDARY, BTN_DESTRUCTIVE };
            int hit = Buttons(t, kd, 2);
            if(hit == 1) go = true;
            if(hit == 0){ s_ksa_asking = false; s_ksa_pw[0] = 0; s_ksa_msg[0] = 0; }
            if(go){
                char e[72]; e[0] = 0;
                if(KEN::SetKsaEnabled(KEN::GetCurrentSession(), false, s_ksa_pw, e, 72)){
                    s_ksa_on = false; s_ksa_asking = false;
                    StrCpy(s_ksa_msg, "It is off. amdo asks for your password", 72); s_ksa_ok = true;
                } else { StrCpy(s_ksa_msg, e[0] ? e : "Could not turn it off", 72); s_ksa_ok = false; }
                for(int q = 0; q < 48; q++) s_ksa_pw[q] = 0;
            }
        }
        if(s_ksa_msg[0]) Info(s_ksa_ok ? "Done" : "Problem", s_ksa_msg, nullptr, s_ksa_ok ? T().success : T().danger);
    }
    EndGroup();
}

extern const SettingsModule g_privacy_module = {
    "privacy", "Privacy & Security", "", privacy_on_show, nullptr, nullptr, nullptr, privacy_build
};
// end of file.
