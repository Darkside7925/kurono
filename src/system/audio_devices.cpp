// audio_devices: see audio_devices.h.
#include "audio_devices.h"
#include "ui_config.h"
#include "../drivers/audio.h"
#include "../drivers/audio_server.h"
#include "../drivers/audio_backend.h"
#include "../drivers/audio_mixer.h"
#include "../drivers/hda.h"
#include "../linux/mic_privacy.h"
#include "../proc/scheduler.h"
#include "../kernel/pci.h"   // locked pci config access

namespace {

uint32_t pci_rd(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t off) {
    uint32_t a = (1u << 31) | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xFC);
    return PCI::Read32Raw(a);
}

// an hd audio controller (class 04, subclass 03) on the pci bus, looked up once:
// the hda backend is only initialised when it wins at boot, so a usb dac that
// won must not hide the built-in speakers from the picker.
bool hda_present() {
    static int cached = -1;
    if (cached >= 0) return cached != 0;
    // 8192 slots: 170 ms in a vm, on the cpu that draws. a waiting frame goes first after every
    // bus, and the answer is kept only when the search is over.
    int found = HDAudio::IsDetected() ? 1 : 0;
    for (uint32_t bus = 0; bus < 256 && !found; bus++) {
        Scheduler::CondResched();
        for (uint32_t dev = 0; dev < 32 && !found; dev++) {
            uint32_t id0 = pci_rd(bus, dev, 0, 0);
            if ((id0 & 0xFFFF) == 0xFFFF) continue;
            bool multi = (pci_rd(bus, dev, 0, 0x0C) >> 16) & 0x80;
            for (uint32_t fn = 0; fn < (multi ? 8u : 1u); fn++) {
                if ((pci_rd(bus, dev, fn, 0) & 0xFFFF) == 0xFFFF) continue;
                uint32_t cls = pci_rd(bus, dev, fn, 0x08) >> 16;
                if (cls == 0x0403) { found = 1; break; }
            }
        }
    }
    cached = found;
    return found != 0;
}

bool usable(AudioBackend* be) {
    if (!be) return false;
    const char* n = be->Name();
    // the null sink and the pc speaker are fallbacks, not devices to pick.
    if (n[0] == 'n' && n[1] == 'u' && n[2] == 'l') return false;
    if (n[0] == 'p' && n[1] == 'c' && n[2] == 's') return false;
    if (be->IsReady()) return true;
    // only the first working backend is brought up at boot: hda counts as
    // present when its controller was found, the legacy cards never.
    if (n[0] == 'h' && n[1] == 'd' && n[2] == 'a') return hda_present();
    return false;
}

void copy(char* d, const char* s, int cap) {
    int i = 0;
    while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

void label_for(AudioBackend* be, char* out, int cap) {
    const char* n = be->Name();
    if (n[0] == 'h' && n[1] == 'd' && n[2] == 'a') { copy(out, "Speakers", cap); return; }
    if (n[0] == 'a' && n[1] == 'c' && n[2] == '9') { copy(out, "AC'97 audio", cap); return; }
    if (n[0] == 's' && n[1] == 'b' && n[2] == '1') { copy(out, "Sound Blaster", cap); return; }
    // usb: the device's own product name, without the "usbaudio: " prefix and
    // the vid:pid tail the backend adds for logs.
    char d[96];
    be->Describe(d, (int)sizeof(d));
    const char* p = d;
    for (int i = 0; d[i]; i++) if (d[i] == ':' && d[i + 1] == ' ') { p = d + i + 2; break; }
    int o = 0;
    for (int i = 0; p[i] && o < cap - 1; i++) {
        if (p[i] == ' ' && p[i + 1] == ' ') break;
        if (p[i] == ' ' && p[i + 1] == 'v' && p[i + 2] == 'i' && p[i + 3] == 'd') break;
        out[o++] = p[i];
    }
    out[o] = 0;
    if (!out[0]) copy(out, n, cap);
}

void key_for(const char* name, char* key, int cap) {
    copy(key, "audio.vol.", cap);
    int p = 0; while (key[p]) p++;
    for (int i = 0; name[i] && p < cap - 1 && i < 16; i++) {
        char c = name[i];
        key[p++] = ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? c : '_';
    }
    key[p] = 0;
}

AudioBackend* nth_usable(int i) {
    int k = 0;
    for (int b = 0; b < AudioServer::BackendCount(); b++) {
        AudioBackend* be = AudioServer::BackendAt(b);
        if (!usable(be)) continue;
        if (k++ == i) return be;
    }
    return nullptr;
}

}  // namespace

namespace AudioDevices {

int OutputCount() {
    int k = 0;
    for (int b = 0; b < AudioServer::BackendCount(); b++) if (usable(AudioServer::BackendAt(b))) k++;
    return k;
}

bool OutputInfo(int i, char* name, int ncap, char* label, int lcap, bool* active, bool* ready) {
    AudioBackend* be = nth_usable(i);
    if (!be) return false;
    if (name) copy(name, be->Name(), ncap);
    if (label) label_for(be, label, lcap);
    if (active) *active = (be == AudioServer::ActiveBackend());
    if (ready) *ready = be->IsReady();
    return true;
}

bool SelectOutput(const char* name) {
    AudioBackend* cur = AudioServer::ActiveBackend();
    if (cur) {
        char k[40]; key_for(cur->Name(), k, (int)sizeof(k));
        UIConfig::SetInt(k, AudioMixer::GetMasterVolume(), true);
    }
    if (!AudioServer::UseBackend(name)) return false;
    AudioServer::NoteUserChoice();   // an output picked here wins over auto-follow
    char k[40]; key_for(name, k, (int)sizeof(k));
    int v = UIConfig::Int(k, -1);
    if (v >= 0 && v <= 100) {
        AudioMixer::SetMasterVolume(v);
        if (Audio::IsAvailable()) Audio::SetMasterVolume(v);
        UIConfig::SetInt("audio.master_volume", v, true);
    }
    UIConfig::Set("audio.output", name, true);
    UIConfig::Save();
    return true;
}

void RememberVolume(int v) {
    AudioBackend* cur = AudioServer::ActiveBackend();
    if (!cur || v < 0 || v > 100) return;
    char k[40]; key_for(cur->Name(), k, (int)sizeof(k));
    UIConfig::SetInt(k, v, true);
}

int InputCount() { return AudioServer::CaptureAvailable() ? 1 : 0; }
int InputVolume() { return AudioServer::CaptureVolume(); }
void SetInputVolume(int v, bool commit) {
    AudioServer::SetCaptureVolume(v);
    if (commit) { UIConfig::SetInt("audio.mic_volume", AudioServer::CaptureVolume(), true); UIConfig::Save(); }
}
int InputLevel() {
    if (!MicPrivacy::Enabled()) return 0;
    AudioServer::MeterPoke();
    return AudioServer::CaptureLevel();
}


namespace {
bool g_side_test = true;
volatile int g_test_busy = 0;
char g_test_name[24];

// sine of a 16 bit phase, integer only (bhaskara), +-32767
int isin(uint16_t ph) {
    int64_t x = ph & 0x7FFF, p = x * (32768 - x);
    int v = (int)((p << 17) / ((5ll << 30) - 4 * p) );
    if (v > 32767) v = 32767;
    return ph & 0x8000 ? -v : v;
}

void side_test_entry() {
    AudioBackend* prev = AudioServer::ActiveBackend();
    const char* prev_name = prev ? prev->Name() : nullptr;
    bool moved = false;
    if (prev_name) {
        int i = 0;
        while (prev_name[i] && prev_name[i] == g_test_name[i]) i++;
        if (prev_name[i] || g_test_name[i]) moved = AudioServer::UseBackend(g_test_name);
    }
    constexpr uint32_t RATE = 48000, PART = RATE * 45 / 100, GAP = RATE * 15 / 100, RAMP = RATE / 100;
    AudioMixer::StreamID id = AudioServer::OpenStreamEx("System sounds", "speaker test", AudioFormat::FMT_S16_LE, RATE, 2);
    if (id != AudioMixer::INVALID_STREAM) {
        int master = AudioMixer::GetMasterVolume();
        AudioMixer::SetVolume(id, master > 50 ? 5000 / master : 100);   // comfortable: never above half volume
        static int16_t chunk[1024 * 2];
        static const uint32_t hz[3] = { 523, 659, 784 };
        for (int part = 0; part < 3; part++) {
            uint16_t ph = 0;
            uint16_t step = (uint16_t)((hz[part] << 16) / RATE);
            for (uint32_t at = 0; at < PART + GAP; ) {
                uint32_t n = PART + GAP - at;
                if (n > 1024) n = 1024;
                for (uint32_t i = 0; i < n; i++) {
                    uint32_t k = at + i;
                    int v = 0;
                    if (k < PART) {
                        uint32_t env = k < RAMP ? k : (PART - k < RAMP ? PART - k : RAMP);
                        v = (int)((int64_t)isin(ph) * 8200 / 32767) * (int)env / (int)RAMP;
                        ph = (uint16_t)(ph + step);
                    }
                    chunk[2 * i]     = part == 1 ? 0 : (int16_t)v;
                    chunk[2 * i + 1] = part == 0 ? 0 : (int16_t)v;
                }
                uint32_t done = 0;
                for (int tries = 0; done < n && tries < 400; tries++) {
                    done += AudioServer::WriteStream(id, chunk + 2 * done, n - done);
                    if (done < n) Scheduler::SleepMs(10);
                }
                at += n;
            }
        }
        AudioServer::DrainStream(id);
    }
    if (moved && prev_name) { Scheduler::SleepMs(2200); AudioServer::UseBackend(prev_name); }
    __atomic_store_n(&g_test_busy, 0, __ATOMIC_RELEASE);
    Scheduler::Exit();
}
}  // namespace

void SetSideTest(bool on) { g_side_test = on; }

void TestOutput(const char* name) {
    if (!g_side_test) { AudioServer::PlayTone(660, 140, 70); return; }
    int idle = 0;
    if (!__atomic_compare_exchange_n(&g_test_busy, &idle, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    copy(g_test_name, name ? name : "", (int)sizeof(g_test_name));
    if (!Scheduler::SpawnKernelProcess("spktest", side_test_entry, PRIO_NORMAL, 64, 16 * 1024))
        __atomic_store_n(&g_test_busy, 0, __ATOMIC_RELEASE);
}

}  // namespace AudioDevices

// end of file.
