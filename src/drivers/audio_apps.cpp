// audio_apps.cpp: kernel implementation of the per-app mixer rows. Groups
// AudioMixer streams by app name and exposes them to the Settings > Sound
// "Apps" card and the Control Center list. Each call takes the audio pump lock
// only for the in-RAM table read/update; persistence (a ui.conf write) happens
// after the lock is released. (mixer)
#include "audio_apps.h"
#include "audio_mixer.h"
#include "audio_server.h"
#include "../proc/spinlock.h"
#include "../system/ui_config.h"

namespace AudioApps {

// linear amplitude -> 0..100 on a perceptual (sqrt) scale: real music sits at
// -18..-12 dBFS (12..25% linear), which a linear bar shows as nearly dead. The
// sqrt is an integer isqrt, no libm. (mixer)
static uint32_t isqrt64(uint64_t n) {
    uint64_t r = 0, bit = 1ull << 62;
    while (bit > n) bit >>= 2;
    while (bit) {
        if (n >= r + bit) { n -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return (uint32_t)r;
}
static int peak_to_pct(uint32_t peak) {
    if (peak == 0) return 0;
    uint64_t x = ((uint64_t)peak * 10000ull) / (uint64_t)AudioFormat::kMixMax;
    int p = (int)isqrt64(x);   // sqrt(0..10000) -> 0..100
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    return p;
}

int Count() {
    SpinLockCpuGuard guard(AudioServer::PumpLock());
    AudioMixer::AppInfo rows[AudioMixer::MAX_APPS];
    return AudioMixer::SnapshotApps(rows, AudioMixer::MAX_APPS);
}

bool Info(int i, char* name, int ncap, int* volume, bool* muted, int* peak,
          bool* playing) {
    if (i < 0) return false;
    AudioMixer::AppInfo rows[AudioMixer::MAX_APPS];
    int n;
    {
        SpinLockCpuGuard guard(AudioServer::PumpLock());
        n = AudioMixer::SnapshotApps(rows, AudioMixer::MAX_APPS);
    }
    if (i >= n) return false;
    const AudioMixer::AppInfo& r = rows[i];
    if (name && ncap > 0) {
        int k = 0;
        while (k < ncap - 1 && r.name[k]) { name[k] = r.name[k]; k++; }
        name[k] = '\0';
    }
    if (volume) *volume = r.volume_pct;
    if (muted)  *muted = r.muted;
    if (playing) *playing = r.playing;
    if (peak) {
        *peak = peak_to_pct(r.peak);
    }
    return true;
}

void SetVolume(const char* name, int pct, bool commit) {
    if (!name || !name[0]) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    {
        SpinLockCpuGuard guard(AudioServer::PumpLock());
        AudioMixer::SetAppVolume(name, pct);
    }
    if (commit) {
        char k[52];
        AudioMixer::AppConfigKey(name, "volume", k, (int)sizeof(k));
        UIConfig::SetInt(k, pct, true);   // outside the lock: this writes a file
    }
}

void SetMute(const char* name, bool mute) {
    if (!name || !name[0]) return;
    {
        SpinLockCpuGuard guard(AudioServer::PumpLock());
        AudioMixer::SetAppMute(name, mute);
    }
    char k[52];
    AudioMixer::AppConfigKey(name, "mute", k, (int)sizeof(k));
    UIConfig::SetInt(k, mute ? 1 : 0, true);
}

}  // namespace AudioApps

// end (mixer)
