#pragma once
// audio_apps: the per-app mixer rows that Settings > Sound "Apps" and the
// Control Center volume list show. One row per app name; every live mixer
// stream that belongs to the app is merged into it. The kernel implementation
// (audio_apps.cpp) groups AudioMixer streams, applies each app's gain/mute in
// the mix, keeps a decaying peak meter and remembers every app's level in
// ui.conf (`audio.app.<name>.volume`, `audio.app.<name>.mute`).
//
// The ring-3 Settings build does NOT link audio_apps.cpp: it re-implements the
// same interface in src/kui/ring3/kui_r3_settings.cpp on top of the settings
// service info keys (audio.app.*) and actions (audio.app.vol / audio.app.mute),
// so settings_mod_audio.cpp can call one API in both builds. (mixer)
#include "../kernel/types.h"

namespace AudioApps {

// App names are stable and short: "Firefox", "Media Player", "System sounds"
// (system/notification tones), the kui app's name, or an unknown pulse
// client's application name. A name longer than 31 chars is truncated.
// A row exists while the app has at least one live stream. (mixer)

// Number of rows now (apps with a live stream). Cheap; safe on the gui thread
// (the kernel impl takes the audio pump lock only for the table read). (mixer)
int  Count();

// Row `i` (0..Count()-1). Any out pointer may be null. name is copied with a
// terminating nul into ncap bytes. volume/peak are 0..100; peak is already
// decayed for a ~30 Hz poll and reads 0 when the app is silent. playing is
// false while every stream of the app is paused. Returns false past the end.
bool Info(int i, char* name, int ncap, int* volume, bool* muted, int* peak,
          bool* playing);

// Live per-app controls. commit=true means the user finished dragging: the
// level is written to ui.conf and applied the next time the app plays. (mixer)
void SetVolume(const char* name, int pct, bool commit);
void SetMute(const char* name, bool mute);

}  // namespace AudioApps

// end (mixer)
