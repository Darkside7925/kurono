#pragma once
// kurono os - software audio mixer. Up to 16 simultaneous streams. Each stream owns a ring buffer of
// canonical (24-bit-in-32) MixSamples at the mixer's internal rate (default 48 000 Hz, stereo). Apps
// push samples into the ring. The mixer pulls from every active stream, sums them, applies master
// volume, EQ and the soft limiter, then hands the period to the active backend.

#include "../kernel/types.h"
#include "audio_format.h"

namespace AudioMixer {

constexpr int      MAX_STREAMS         = 16;
constexpr uint32_t INTERNAL_RATE       = 48000;
constexpr int      INTERNAL_CHANNELS   = 2;
constexpr uint32_t PERIOD_FRAMES       = 1024;     // 21.3 ms @ 48 kHz
constexpr uint32_t STREAM_RING_FRAMES  = 32768;    // 683 ms ring per stream - bigger
                                                   // headroom so a compositor / decode
                                                   // stall drains the ring without an
                                                   // underrun click (producer can fall
                                                   // ~0.68 s behind).

using StreamID = int;
constexpr StreamID INVALID_STREAM = -1;

enum StreamState : uint8_t {
    STREAM_FREE     = 0,    // slot is unused
    STREAM_PLAYING  = 1,    // pulling samples from the ring
    STREAM_PAUSED   = 2,    // ring drained but still owned
    STREAM_FADING   = 3,    // volume ramping toward zero, will close on silence
    STREAM_DRAINING = 4,    // app closed write side; play remaining then free
};

struct StreamStats {
    uint64_t frames_written;
    uint64_t frames_consumed;
    uint32_t underruns;     // ring went empty mid-playback
    uint32_t overflows;     // app overran the ring
    uint32_t peak_level;    // this stream's decaying peak (0..kMixMax)
};

// One per-app mixer row: the live streams that share an app name, merged.
// volume/mute are the app group's controls (persisted by the caller); peak is
// the max decaying peak over the group's streams. (mixer)
constexpr int MAX_APPS = 16;   // one per stream slot; only live apps need a row
struct AppInfo {
    char     name[32];
    int      volume_pct;   // 0..100
    bool     muted;
    uint32_t peak;         // 0..kMixMax, already decayed
    int      streams;      // live streams in the group
    bool     playing;      // at least one stream is PLAYING/DRAINING
};

// Open a new stream at the given source format/rate/channels.  Samples
// written to this stream will be converted to the mixer's internal
// (24-bit, INTERNAL_RATE, INTERNAL_CHANNELS) format on the fly.
//
// `name` is for diagnostics only and may be nullptr.
// Returns INVALID_STREAM if no slots are free.  ids carry a generation, so
// an id kept after its stream was freed and the slot reused is ignored by
// every call below instead of hitting the new stream.
StreamID Open(const char* name,
              AudioFormat::SampleFormat fmt,
              uint32_t sample_rate,
              int channels);

// Open a stream owned by app `app` (e.g. "Firefox", "Media Player", "System
// sounds"). Streams that share an app name are merged into one mixer row and
// share that app's gain/mute; `name` is still the per-stream diagnostic name.
// Open() is OpenEx(name, name, ...). (mixer)
StreamID OpenEx(const char* app, const char* name,
                AudioFormat::SampleFormat fmt,
                uint32_t sample_rate,
                int channels);

// Close the stream.  Any unplayed samples in the ring are discarded
// after a 5 ms fade-out.  Safe to call on INVALID_STREAM.
void Close(StreamID id);
// hard stop: free every slot immediately (no fade, no drain). used by
// `audio stop` to end a stuck playback and by restart paths.
int  StopAll();

// frees every stream opened by the scheduler task pid at once, without a fade. It is used when
// that task is gone, for example after a kill from the task manager. Returns the number of slots
// freed.
int  CloseOwnedBy(uint32_t pid);

// Tell the mixer "this is the last batch of samples - when the ring
// drains, free the stream automatically".  Useful for one-shot sounds.
void Drain(StreamID id);
void SetPrebuf(StreamID id, uint32_t frames);   // wait for this much before starting
void SetLowLatency(StreamID id, bool on);        // a conversation: keep the way to the speaker short
uint32_t LowLatencyDry();                       // how often one of those streams ran dry since boot
bool WantLowLatency();                          // one of the streams that play asks for it
// a stream that is being fed has less than `frames` queued: its next piece is on the way,
// so the pump waits for it while the card still has sound
bool Waiting(uint32_t frames);
// drop what a client that ignores our requests has piled up beyond `keep` frames
uint32_t TrimTo(StreamID id, uint32_t keep);
void StartNow(StreamID id);                     // end a prebuffer wait
void Flush(StreamID id);                        // drop queued audio, stream stays open

// Push samples into the stream.  Returns the number of *frames*
// actually accepted (may be less than `frames` if the ring is near
// full).  Format conversion happens here.
uint32_t Write(StreamID id, const void* src, uint32_t frames);

// Per-stream controls.
void  SetVolume(StreamID id, int volume_0_to_100);
int   GetVolume(StreamID id);
void  SetPan   (StreamID id, int pan_minus100_to_100);    // -100=L, +100=R
void  SetMute  (StreamID id, bool mute);
// pause/resume playback without dropping the ring (pulse CORK): a paused
// stream keeps accepting Write()s but the mixer stops pulling from it.
void  SetPaused(StreamID id, bool paused);
bool  IsActive (StreamID id);
StreamState GetState(StreamID id);
StreamStats GetStats(StreamID id);

// Per-app controls (the mixer row for a group of streams that share a name).
// The caller must hold the audio pump lock (the AudioApps layer does); Tick()
// reads the table on the audio path. SetAppVolume/SetAppMute are in-RAM only:
// the UI layer persists them to ui.conf. (mixer)
int   SnapshotApps(AppInfo* out, int max);
void  SetAppVolume(const char* app, int volume_0_to_100);
void  SetAppMute(const char* app, bool mute);
int   GetAppVolume(const char* app);
bool  GetAppMute(const char* app);
// ui.conf key for one app setting: audio.app.<sanitized>.<leaf>. shared by the
// mixer (load) and the UI layer (save). (mixer)
void  AppConfigKey(const char* app, const char* leaf, char* out, int cap);
// kurono.appmix=0: ignore per-app gain/mute in the mix (rows still list). (mixer)
void  SetAppMixEnabled(bool on);
bool  AppMixEnabled();

// kurono.mixtest hook: mix one period into `out` (PERIOD_FRAMES *
// INTERNAL_CHANNELS int16) with no backend. The caller holds the pump lock;
// used only by the boot mixer self-test. (mixer)
void  RenderPeriodForTest(int16_t* out);

// Master controls.
void  SetMasterVolume(int volume_0_to_100);
int   GetMasterVolume();
void  SetMasterMute  (bool mute);
bool  GetMasterMute  ();

// Master 3-band shelving EQ in q12 fixed point gain (4096 = 0 dB).
//   bass:    < 250 Hz
//   mid:     250 Hz .. 4 kHz
//   treble:  > 4 kHz
// Each gain in [256 (-12 dB), 16384 (+12 dB)].  4096 is bypass.
void  SetEqGains(int32_t bass_q12, int32_t mid_q12, int32_t treble_q12);
void  GetEqGains(int32_t* bass_q12, int32_t* mid_q12, int32_t* treble_q12);

// Optional soft-knee limiter.  When enabled, the master sum is run
// through a per-sample attenuator that prevents hard-clipping.  Adds
// ~0.5 ms of look-back smoothing.
void  SetLimiterEnabled(bool on);
bool  IsLimiterEnabled();

// Boot the mixer.  Must be called after AudioDMA::Init() and before any
// driver registers a backend.  Idempotent.
void  Init();

// Per-frame pump.  Called from the kernel main loop.  Pulls one period
// worth of frames from every active stream, mixes them, applies master
// effects, and submits to the active backend.  Return value is the
// number of frames the backend actually accepted.
uint32_t Tick(uint32_t frames = PERIOD_FRAMES);

// Diagnostics.
int   ActiveStreamCount();
bool  Audible();   // some stream is playing something louder than silence
const char* StreamName(StreamID id);
void  Dump();

// Backend selection helpers - implemented in audio_server.cpp.
// AudioMixer itself only knows about the AudioBackend interface.

} // namespace AudioMixer
