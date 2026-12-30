// laptop_keys: see laptop_keys.h.
#include "laptop_keys.h"
#include "audio_devices.h"
#include "backlight.h"
#include "osd.h"
#include "ui_config.h"
#include "../drivers/audio.h"
#include "../drivers/audio_mixer.h"
#include "../net/network.h"
#include "../drivers/graphics.h"
#include "../drivers/serial.h"
#include "../net/unix_socket.h"

namespace LaptopKeys {

namespace {
// the level to show after a brightness key: the driven backlight, else the
// compositor's dim (what Backlight::Step falls back to).
int BacklightLevel() {
    int b = Backlight::Get();
    if (b < 0) b = UIConfig::Int("display.brightness", 100);
    return b;
}

void set_volume(int v) {
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    AudioMixer::SetMasterVolume(v);
    if (Audio::IsAvailable()) Audio::SetMasterVolume(v);
    if (v > 0 && AudioMixer::GetMasterMute()) AudioMixer::SetMasterMute(false);
    UIConfig::SetInt("audio.master_volume", v, true);
    AudioDevices::RememberVolume(v);
    Osd::ShowVolume(v);
    Graphics::MarkUIDirty();
}
}  // namespace

bool Handle(Key k, bool pressed) {
    switch (k) {
        case KEY_MUTE: case KEY_VOLUMEDOWN: case KEY_VOLUMEUP: case KEY_PLAYPAUSE:
        case KEY_BRIGHTNESSDOWN: case KEY_BRIGHTNESSUP: case KEY_WLAN:
            break;
        default:
            return false;
    }
    if (!pressed) return true;
    SerialLogger::Log("[keys] system key ");
    SerialLogger::LogDec((int)k - (int)KEY_MUTE);
    SerialLogger::Log("\r\n");
    switch (k) {
        case KEY_MUTE: {
            bool m = !AudioMixer::GetMasterMute();
            AudioMixer::SetMasterMute(m);
            if (Audio::IsAvailable()) Audio::SetMuted(m);
            UIConfig::SetInt("audio.muted", m ? 1 : 0, true);
            Osd::ShowMute(m);
            Graphics::MarkUIDirty();
            break;
        }
        case KEY_VOLUMEDOWN: set_volume(AudioMixer::GetMasterVolume() - 6); break;
        case KEY_VOLUMEUP:   set_volume(AudioMixer::GetMasterVolume() + 6); break;
        case KEY_BRIGHTNESSDOWN: Backlight::Step(-1); Osd::ShowBrightness(BacklightLevel()); break;
        case KEY_BRIGHTNESSUP:   Backlight::Step(+1); Osd::ShowBrightness(BacklightLevel()); break;
        case KEY_WLAN: {
            if (WiFi::DetectedLink() != WiFi::LINK_WIFI) break;
            bool on = WiFi::GetState() == WIFI_OFF;
            if (on) { WiFi::Enable(); WiFi::Scan(); } else WiFi::Disable();
            UIConfig::SetInt("net.wifi_enabled", on ? 1 : 0, true);
            Osd::ShowWifi(on);
            break;
        }
        case KEY_PLAYPAUSE: {
            // tell the media player, when one runs (apps/media_player.cpp listens)
            int sd = UnixSocket::Create(UnixSocket::UNIX_SOCK_STREAM);
            if (sd < 0) break;
            if (UnixSocket::Connect(sd, "/tmp/kurono-media.sock") == 0) {
                static const char msg[] = "playpause";
                UnixSocket::Send(sd, msg, sizeof(msg), 0);
            }
            UnixSocket::Close(sd);
            break;
        }
        default: break;
    }
    return true;
}

}  // namespace LaptopKeys

// end of file.
