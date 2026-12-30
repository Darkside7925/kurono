//  kurono os - settings module: sound
//  master volume (live through the mixer and the legacy audio path the menu
//  bar reads), mute, a test tone, and what the audio server actually drives.
//  volume + mute persist and are restored at boot (SystemSettings::RestoreAtBoot).
#include "system_settings.h"
#include "../drivers/audio.h"
#include "../drivers/audio_server.h"
#include "../drivers/audio_mixer.h"
#include "../drivers/audio_backend.h"
#include "../drivers/hda.h"
#include "../system/ui_config.h"
#include "../system/audio_devices.h"
#include "../linux/mic_privacy.h"
#include "../drivers/audio_apps.h"
#include "../drivers/graphics.h"
#include "../ui/mixer_glyph.h"
#include "settings_kit.h"

using namespace SettingsUI;

static int  s_master = 75;
static bool s_muted  = false;
static bool s_restart_done = false, s_restart_ok = false;
static bool s_stop_done = false;
static int  s_stopped = 0;

static const char* hda_vendor_name(uint16_t vid){
    switch(vid){
        case 0x10EC: return "Realtek";
        case 0x8086: return "Intel";
        case 0x1AF4: return "Red Hat";
        case 0x1002: return "AMD";
        case 0x10DE: return "NVIDIA";
        case 0x14F1: return "Conexant";
        case 0x11D4: return "Analog Devices";
        case 0x1106: return "VIA";
        case 0x1013: return "Cirrus Logic";
        default:     return "HD Audio codec";
    }
}

static void audio_on_show(){
    AudioServer::ServerStatus st = AudioServer::GetStatus();
    s_master = AudioMixer::GetMasterVolume();
    if(s_master < 0 || s_master > 100) s_master = st.master_volume;
    s_muted  = st.master_muted;
}

static void apply_volume(bool persist){
    AudioMixer::SetMasterVolume(s_master);
    if(Audio::IsAvailable()) Audio::SetMasterVolume(s_master);
    if(persist){
        AudioDevices::RememberVolume(s_master);   // each output keeps its own level
        UIConfig::SetInt("audio.master_volume", s_master, true); UIConfig::Save();
    }
}
static void apply_mute(){
    AudioMixer::SetMasterMute(s_muted);
    if(Audio::IsAvailable()) Audio::SetMuted(s_muted);
    UIConfig::SetInt("audio.muted", s_muted ? 1 : 0, true);
    UIConfig::Save();
}

// the per-app mixer card: one compact row per playing app (icon, name, volume
// slider with a live level meter, mute). The numbers come from AudioApps:: in
// both builds (the ring-3 build reads them through the settings service). (mixer)
static void mixer_card(){
    int n = AudioApps::Count();
    if(n <= 0){
        if(Drawing()) Graphics::RequestFrameAt(SKit::C.now + 250u);   // look again soon: an app may start playing
        Group("Programs", "Each keeps a volume of its own.");
        Info("Playing now", "Nothing");
        EndGroup();
        return;
    }
    if(n > 12) n = 12;
    bool moving = false;
    Group("Programs", "Each keeps a volume of its own.");
    for(int i = 0; i < n; i++){
        char nm[40]; int vol = 100, peak = 0; bool mu = false, pl = true;
        if(!AudioApps::Info(i, nm, (int)sizeof(nm), &vol, &mu, &peak, &pl)) continue;
        if(peak > 0 && pl && !mu) moving = true;
        int ch = AppVolume(nm, &vol, &mu, peak, pl);
        if(ch & 1) AudioApps::SetVolume(nm, vol, Committed());
        if(ch & 2) AudioApps::SetMute(nm, mu);
    }
    EndGroup();
    // the meters move on their own: keep the page repainting while anything plays (mixer)
    if(Drawing()){ if(moving) Graphics::MarkUIDirty(); else Graphics::RequestFrameAt(SKit::C.now + 250u); }
}
// a level: the number, a long track with what is heard right now under it, and for the
// output a mute button. returns 1 the value moved, 2 it is final, 4 mute was pressed.
static int level_row(const char* id, int& vol, int peak, bool muted, bool mute_button){
    Rect r = Wide(92);
    const Theme& t = T();
    const int bw = 44, tx = r.x + 128, tw = r.w - 128 - bw - 28, cy = r.y + 40;
    Act a = Zone(id, tx - 14, r.y + 14, r.w ? tw + 28 : 0, 52), m = Zone("mute", r.x + r.w - bw, cy - 18, r.w && mute_button ? bw : 0, 36);
    auto at = [&](int px) -> int { int v = (int)(((long long)(px - tx) * 100 + tw / 2) / (tw > 0 ? tw : 1)); return v < 0 ? 0 : (v > 100 ? 100 : v); };
    int ret = 0;
    if(Eventing() && r.w){
        int v = vol; bool done = false;
        if(a.press || (a.drag && !a.release)) v = at(a.mx);
        if(a.release) done = true;
        if(a.key == SKit::K_LEFT){ v -= 5; done = true; }
        if(a.key == SKit::K_RIGHT){ v += 5; done = true; }
        v = v < 0 ? 0 : (v > 100 ? 100 : v);
        if(v != vol || done){ vol = v; if(done || a.press || a.drag) Took(done); ret |= 1 | (done ? 2 : 0); }
        if(mute_button && m.click){ Took(true); ret |= 4; }
    }
    if(!Drawing() || !r.w) return ret;
    char b[8]; IntToStr(vol, b, 8);
    const int face = SKit::L().title_face >= 3 ? SKit::L().title_face : 1;
    SKit::TextIn(r.x, r.y + 8, 52.0f, b, muted ? t.text3 : t.text, face);
    const float f = a.held ? (float)vol / 100.0f : Spring(a.id ^ 1u, (float)vol / 100.0f, 0);
    float g = Spring(a.id ^ 2u, a.held ? 1.0f : (a.hover ? 0.5f : 0.0f), 0);
    const int h = 12, x1 = tx + (int)(f * (float)tw + 0.5f);
    Bar(tx, cy - h / 2, tw, h, f < 0 ? 0 : (f > 1 ? 1 : f), muted ? t.text3 : t.accent);
    const bool ink = SKit::L().ctl == 1 || SKit::L().ctl == 3 || SKit::L().ctl == 4;
    const int kw = 14, kh = 30 + (int)(g * 4.0f);
    if(ink) FillRound(x1 - kw / 2 - 2, cy - kh / 2 - 2, kw + 4, kh + 4, SKit::L().ctl == 1 ? 2 : 9, t.text);
    FillRound(x1 - kw / 2, cy - kh / 2, kw, kh, SKit::L().ctl == 1 || SKit::L().ctl == 5 ? 1 : 7, ink ? t.bg : (SKit::L().ctl == 5 ? t.focus : 0xFFFFFFFFu));
    if(!ink && !t.dark) StrokeRound(x1 - kw / 2, cy - kh / 2, kw, kh, 7, 0xFF000000u, 70);
    Ring(a, tx - 8, cy - 18, tw + 16, 36, 10);
    float p = Spring(a.id ^ 3u, muted ? 0.0f : (float)peak / 100.0f, 0);
    FillRound(tx, cy + 24, tw, 3, 1, t.track, 150);
    if(p > 0.005f) FillRound(tx, cy + 24, (int)(p * (float)tw), 3, 1, peak >= 90 ? t.danger : t.success);
    if(!mute_button) return ret;
    uint32_t c = SKit::CtlBox(r.x + r.w - bw, cy - 18, bw, 36, muted ? 1 : 0, Spring(m.id ^ 1u, m.hover ? 1.0f : 0.0f, 0), Spring(m.id ^ 2u, m.held ? 1.0f : 0.0f, 0));
    Icon(SKit::IC_SOUND, r.x + r.w - bw + 12, cy - 10, 20, c);
    if(muted) Line((float)(r.x + r.w - bw) + 12, (float)cy - 9, (float)(r.x + r.w) - 13, (float)cy + 10, 2.2f, c);
    Ring(m, r.x + r.w - bw, cy - 18, bw, 36, SKit::L().r < 18 ? SKit::L().r : 18);
    return ret;
}
static void output_level(int peak){
    const int what = level_row("level", s_master, peak, s_muted, true);
    if(what & 1) apply_volume((what & 2) != 0);
    if(what & 4){ s_muted = !s_muted; apply_mute(); }
}
// the microphone: its volume, and under it what it hears while this page is open
static void microphone(){
    const bool have = AudioDevices::InputCount() != 0;
    Group("Microphone", have && MicPrivacy::Enabled() ? "Its volume, and under it what it hears while this page is open." : nullptr);
    if(!have){
        Info("Microphone", "No microphone was found");
    } else if(!MicPrivacy::Enabled()){
        Info("Microphone", "Turned off on the privacy page");
    } else {
        EndGroup();
        int vol = AudioDevices::InputVolume(), peak = 0;
        if(Drawing()){ peak = AudioDevices::InputLevel(); Graphics::RequestFrameAt(SKit::C.now + 60u); }
        PushId(900);
        const int what = level_row("mic", vol, peak, false, false);
        PopId();
        if(what & 1) AudioDevices::SetInputVolume(vol, (what & 2) != 0);
        Group("");
    }
    if(Nav("Who may listen")) GoTo("privacy");
    EndGroup();
}

static void audio_build(){
    AudioServer::ServerStatus st = AudioServer::GetStatus();
    char buf[96];
    int peak = 0, na = AudioApps::Count();
    for(int i = 0; i < na && i < 12; i++){ char nm[40]; int v = 0, p = 0; bool mu = false, pl = false; if(AudioApps::Info(i, nm, 40, &v, &mu, &p, &pl) && pl && !mu && p > peak) peak = p; }
    output_level(peak);

    Group("Output");
    {
        static char lb[6][48]; char nm[6][24]; const char* items[6]; int n = 0, cur = 0;
        const int cnt = AudioDevices::OutputCount();
        for(int i = 0; i < cnt && n < 6; i++){
            bool act = false, rdy = false;
            if(!AudioDevices::OutputInfo(i, nm[n], 24, lb[n], 48, &act, &rdy)) continue;
            if(act) cur = n;
            items[n] = lb[n]; n++;
        }
        if(n > 1){ int sel = cur; if(Dropdown("Play on", items, n, &sel) && sel != cur && AudioDevices::SelectOutput(nm[sel])) s_master = AudioMixer::GetMasterVolume(); }
        if(n > 0){ if(Button(n == 1 ? lb[0] : "Left, right, then both", "Play a test", BTN_SECONDARY, s_muted ? "Muted, so there is nothing to hear" : nullptr)) AudioDevices::TestOutput(nm[cur]); }
        else Info("Play on", st.backend_ready ? "The only output" : "No sound device was found", nullptr, st.backend_ready ? 0 : T().warn);
    }
    EndGroup();

    mixer_card();   // Programs: a volume, mute and meter per playing app (mixer)

    microphone();

    Group("When it is stuck");
    {
        if(s_restart_done) StrCpy(buf, s_restart_ok ? "Done" : "It did not come back. The system log says why", 96);
        if(Button("Open the sound device again", "Restart sound", BTN_SECONDARY, s_restart_done ? buf : nullptr)){ s_restart_ok = AudioServer::RestartActive(); s_restart_done = true; }
        char sb[48]; IntToStr(s_stopped, sb, 48); StrApp(sb, s_stopped == 1 ? " sound stopped" : " sounds stopped", 48);
        if(Button("End everything that plays", "Stop all", BTN_SECONDARY, s_stop_done ? sb : nullptr)){ s_stopped = AudioServer::StopAllStreams(); s_stop_done = true; }
        StrCpy(buf, (st.backend_name && st.backend_name[0]) ? st.backend_name : "none", 96);
        if(HDAudio::IsDetected() && HDAudio::GetCodecCount() > 0 && HDAudio::GetCodecVendor(0)){ StrApp(buf, ", ", 96); StrApp(buf, hda_vendor_name((uint16_t)(HDAudio::GetCodecVendor(0) >> 16)), 96); }
        Info("Driver", buf, nullptr, st.backend_ready ? T().success : T().text3);
        IntToStr((int)(st.backend_rate ? st.backend_rate : AudioMixer::INTERNAL_RATE), buf, 96); StrApp(buf, " Hz, 16 bit, stereo", 96);
        Info("Format", buf);
    }
    EndGroup();
}

extern const SettingsModule g_audio_module = {
    "audio", "Sound", "", audio_on_show, nullptr, nullptr, nullptr, audio_build
};
// end of file.
