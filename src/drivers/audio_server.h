#pragma once
// kurono os - unified audio server, high-level API. AudioServer is the single entry point for apps and
// drivers. It owns the active backend, selected at boot from sb16, ac97, hda or pcspk, and exposes a
// stream-oriented API on top of the software mixer. The legacy Audio::, HDAudio:: and AC97:: classes
// still exist.

#include "../kernel/types.h"
#include "audio_format.h"
#include "audio_mixer.h"
#include "audio_backend.h"

// fwd decl only (../proc/spinlock.h) - callers of PumpLock() include it.
class Spinlock;

namespace AudioServer {

// One-time bring-up.  Calls AudioDMA::Init(), AudioMixer::Init(), then
// probes each registered backend in priority order:
//   1. HDA  (preferred - handles QEMU intel-hda + most modern PCs)
//   2. AC97 (mid-90s onward - lots of integrated chipsets)
//   3. SB16 (legacy ISA - QEMU's `-device sb16`)
//   4. PCSPK (PIT square wave - never fails, last resort)
// The first one whose Init() returns true becomes ActiveBackend().
void Init();

// Backend registry helpers (called by each backend's static init).
void          RegisterBackend(AudioBackend* be);
AudioBackend* ActiveBackend();
const char*   ActiveBackendName();
// registry walk for the control center's output picker. BackendAt returns
// nullptr past the end; entries include backends that are registered but not
// currently initialised (IsReady false).
int           BackendCount();
AudioBackend* BackendAt(int index);
// look a registered backend up by its Name(), and switch to it at run time
// (brings it up if needed). used by `audio use` and usb hotplug.
AudioBackend* FindBackend(const char* name);
bool          UseBackend(const char* name);

// A human picked an output (shell `audio use`, the control centre). The KLD
// backend's automatic follow asks HotplugFollowAllowed() before it switches the
// mixer; usb hotplug keeps its own older flag (UsbAudio::NoteUserChoice).
// UseBackend() itself does not set this: the automatic paths use the same call.
void          NoteUserChoice();
bool          HotplugFollowAllowed();

// One-shot tone synthesis.  Generates a sine wave of `freq` Hz for
// `duration_ms`, opens a transient mixer stream, writes the samples,
// and schedules auto-Drain so the stream frees when the tone ends.
//
// Used by the system Beep / accessibility notifications / settings UI.
// `volume` is 0..100; the master volume still applies on top of it.
void PlayTone(int freq_hz, int duration_ms, int volume_0_to_100);

// Convenience: a single keystroke beep (880 Hz, 60 ms, vol 60).
void Beep();

// Play one-shot PCM through a transient mixer stream.  Returns true if
// the stream was successfully opened and the data queued.  The caller
// keeps ownership of `pcm`; the mixer copies into its ring.
bool PlayPCM(const void* pcm, uint32_t bytes,
             AudioFormat::SampleFormat fmt, uint32_t rate, int channels);

// spec-named one-shot playback for s16 pcm.  thin wrapper over PlayPCM:
// `samples` is the total number of int16 samples across all channels
// (i.e. interleaved, not per-channel frames), so the byte count is
// samples * sizeof(int16_t).  format is fixed to signed 16-bit le.
bool PlayBuffer(const int16_t* pcm, size_t samples,
                uint32_t sampleRate, uint8_t channels);

// Stream-oriented API (thin wrapper around AudioMixer for symmetry).
AudioMixer::StreamID OpenStream(const char* name,
                                AudioFormat::SampleFormat fmt,
                                uint32_t rate, int channels);
// OpenStream with an explicit app group for the per-app mixer rows. (mixer)
AudioMixer::StreamID OpenStreamEx(const char* app, const char* name,
                                  AudioFormat::SampleFormat fmt,
                                  uint32_t rate, int channels);
uint32_t WriteStream(AudioMixer::StreamID id, const void* src, uint32_t frames);
void     CloseStream(AudioMixer::StreamID id);
void     DrainStream(AudioMixer::StreamID id);
// locked AudioMixer::CloseOwnedBy: drop every stream a gone process opened.
int      ReleaseStreamsOf(uint32_t pid);

// capture (microphone) stream API: one hardware capture source, delivered in
// the requesting client's sample format/rate/channels. CaptureReadLocked is
// called by PulseServer::Pace while it already holds PumpLock().
using CaptureID = int;
constexpr CaptureID INVALID_CAPTURE = -1;
constexpr uint32_t CAPTURE_MAX_SRC_FRAMES = 2048;   // 8 KB stereo s16 raw fragment
bool      CaptureAvailable();
CaptureID CaptureOpen(AudioFormat::SampleFormat fmt, uint32_t rate, int channels);
uint32_t  CaptureAvailLocked(CaptureID id);   // 48 kHz frames waiting for this stream
uint32_t  CaptureReadRawLocked(CaptureID id, int16_t* out, uint32_t max_frames);
void      CaptureConvert(const int16_t* src, uint32_t src_frames, void* out, uint32_t out_frames,
                         AudioFormat::SampleFormat fmt, int channels, uint32_t rate,
                         uint32_t* acc, int16_t* cur_l, int16_t* cur_r);
void      CaptureClose(CaptureID id);
bool      CaptureActive();
// the microphone's volume (0..100, 100 is what the device delivers) and a level for a
// meter. a meter poke keeps the microphone open for one second.
int  CaptureVolume();
void SetCaptureVolume(int pct);
void MeterPoke();
int  CaptureLevel();

// Per-tick pump.  Called from the kernel main loop.
void Tick();

// reopen the active backend (usb audio re-runs its iso/rate/volume bring-up,
// hd audio re-runs controller + codec init; other backends stop + init). this
// is what `audio restart` and the settings/control center buttons call.
bool RestartActive();

// hard stop every mixer stream (no fade, no drain). the current period still
// drains, then the backend goes idle. returns how many streams were dropped.
int StopAllStreams();

// preferred pump entry: takes the audio lock, pumps, and (optionally) runs
// the pulse pacing pass. the dedicated audio kernel process calls this.
void LockedTick();
// pump cadence since the last call (read and reset): pumps run and the longest gap in ms.
void PumpStats(uint32_t* calls, uint32_t* max_gap_ms);
uint64_t FramesSubmitted();   // to the active backend since boot
void SetLowLatency(bool on);
uint32_t TargetFrames();      // what the pump keeps queued at the card just now

// backup pump for the pit timer path. if the audio process has not pumped recently and
// the lock is free, run one pump inline; it only tries the lock and never spins in an interrupt.
void TickFromTimer();

// pause/resume a stream (pulse CORK) under the audio lock.
void PauseStream(AudioMixer::StreamID id, bool paused);

// the pump lock itself, for the one caller that must compose several
// per-stream reads/writes atomically: pulse's Pace() pass pairs its
// liveness check + GetStats + request accounting against stream closes
// arriving in client syscall context on other cpus. everything else
// should use the locked wrappers above instead.
Spinlock& PumpLock();

// Diagnostics.
struct ServerStatus {
    const char* backend_name;
    bool        backend_ready;
    uint32_t    backend_rate;
    int         active_streams;
    int         master_volume;
    bool        master_muted;
    uint64_t    total_periods_submitted;
};
ServerStatus GetStatus();
void Dump();

} // namespace AudioServer
