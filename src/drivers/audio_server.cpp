//  kurono os - unified audio server (implementation)
#include "audio_server.h"
#include "audio_dma.h"
#include "audio_mixer.h"
#include "audio_backend.h"
#include "usb_audio.h"
#include "hda.h"
#include "serial.h"
#include "timer.h"
#include "../kernel/types.h"
#include "../proc/spinlock.h"

namespace AudioServer {

// the audio pump lock: serializes the mixer/backend pump against stream
// writes arriving from linux syscall contexts on other cpus (the pulse
// server's on_data runs in the CLIENT's syscall context - unlocked mixer
// ring updates from two cpus tore rd/wr/count and clicked). all the public
// stream entry points below take it; the pit backup pump try-locks it.
static Spinlock g_pump_lock;
// last successful pump timestamp - the pit backup fires when this goes
// stale (audio process starved by userland threads).
static volatile uint32_t g_last_pump_ms = 0;

// Backend registry.  Backends register a static instance via
// RegisterBackend() before AudioServer::Init() runs (called from each
// backend's translation unit).  Registration order doesn't matter; Init()
// re-orders by priority.
static constexpr int kMaxBackends = 8;
static AudioBackend* g_backends[kMaxBackends] = {};
static int           g_backend_count          = 0;
static AudioBackend* g_active                  = nullptr;
static bool          g_user_choice              = false;
static uint64_t      g_periods_submitted       = 0;
static bool          g_idle_pending            = false;   // backend still blanking its ring
static bool          g_idle_first              = true;
static uint32_t      g_stat_prev_ms            = 0;   // last pump time with streams live
static uint32_t      g_stat_max_gap            = 0;
static uint32_t      g_stat_calls              = 0;

// pump cadence since the last call: how many pumps ran and the longest gap between two
// of them while a stream was open. read-and-reset.
static uint64_t g_frames_submitted = 0;
uint64_t FramesSubmitted() { return g_frames_submitted; }

// with a conversation playing the card's queue is kept as short as the pump's own
// punctuality allows: the longest wait between two visits in the last seconds plus a
// margin. music and films keep the 128 ms. kurono.audio.lowlat=0: always 128 ms in
// whole periods, and no waiting for a stream whose data is on the way.
static bool g_audio_lowlat = true;
void SetLowLatency(bool on) { g_audio_lowlat = on; }
static uint32_t g_gap_peak = 0, g_gap_peak_ms = 0, g_target_frames = 0;
uint32_t TargetFrames() { return g_target_frames; }
static uint32_t target_frames(uint32_t gap, uint32_t now) {
    if (gap > 100) gap = 100;
    if (gap >= g_gap_peak) { g_gap_peak = gap; g_gap_peak_ms = now; }
    else if (now - g_gap_peak_ms > 5000u) { g_gap_peak_ms = now - 4000u; g_gap_peak--; }   // down 1 ms a second
    const uint32_t full = AudioMixer::PERIOD_FRAMES * g_active->TargetPeriods();
    if (!g_audio_lowlat || !AudioMixer::WantLowLatency()) return full;
    // the program itself came late and its stream ran dry: this machine is busy, so it gets
    // 15 ms more to come late in, given back at 1 ms in 2 s
    static uint32_t s_dry = 0, s_extra = 0, s_extra_ms = 0;
    const uint32_t dry = AudioMixer::LowLatencyDry();
    if (dry != s_dry) {
        s_dry = dry;
        if (now - s_extra_ms > 300u || !s_extra) { s_extra = s_extra + 15 > 60 ? 60 : s_extra + 15; s_extra_ms = now; }
    } else if (s_extra && now - s_extra_ms > 2000u) { s_extra--; s_extra_ms = now; }
    uint32_t want = (g_gap_peak + 10 + s_extra) * 48;
    if (want < g_active->MinFrames()) want = g_active->MinFrames();
    return want < full ? want : full;
}
void PumpStats(uint32_t* calls, uint32_t* max_gap_ms) {
    if (calls) *calls = g_stat_calls;
    if (max_gap_ms) *max_gap_ms = g_stat_max_gap;
    g_stat_calls = 0; g_stat_max_gap = 0; g_stat_prev_ms = 0;
}

// Stable priority by name - earlier in the list wins.
static int BackendPriority(const char* name) {
    if (!name) return 99;
    if (name[0] == 'u' && name[1] == 's' && name[2] == 'b') return -1;   // a plugged usb dac wins over hda
    // the KLD sound container outranks every built-in codec: the boot only
    // registers it for kurono.kld.audio=1, so its Init() decides (it refuses
    // before the flag and before the container's PCM attaches). without this it
    // ranked below pcspk and a real HDA PCM never became the mixer's backend.
    //
    if (name[0] == 'k' && name[1] == 'l' && name[2] == 'd') return 0;
    if (name[0] == 'h' && name[1] == 'd' && name[2] == 'a') return 1;
    if (name[0] == 'a' && name[1] == 'c' && name[2] == '9') return 2;
    if (name[0] == 's' && name[1] == 'b' && name[2] == '1') return 3;
    if (name[0] == 'p' && name[1] == 'c' && name[2] == 's') return 4;
    if (name[0] == 'n' && name[1] == 'u' && name[2] == 'l') return 9;
    return 5;
}

void RegisterBackend(AudioBackend* be) {
    if (!be || g_backend_count >= kMaxBackends) return;
    g_backends[g_backend_count++] = be;
    SerialLogger::Log("[AudioServer] Registered backend: ");
    SerialLogger::Log(be->Name());
    SerialLogger::Log("\r\n");
}

AudioBackend* ActiveBackend() { return g_active; }

// a backend that was just switched away from keeps getting Idle() calls until it has
// blanked its ring, so it does not replay stale audio when it is selected again
static AudioBackend* g_scrub_be    = nullptr;
static bool          g_scrub_first = false;

static bool name_eq(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
AudioBackend* FindBackend(const char* name) {
    for (int i = 0; i < g_backend_count; i++) if (name_eq(g_backends[i]->Name(), name)) return g_backends[i];
    return nullptr;
}

// make a backend active at run time. bring the new one up outside the pump lock, swap
// under the lock, and leave the old one initialised.
bool UseBackend(const char* name) {
    AudioBackend* nb = FindBackend(name);
    if (!nb) return false;
    if (!nb->IsReady()) {
        bool ok;
        if (name_eq(nb->Name(), "usbaudio")) {
            ok = nb->Init() && nb->IsReady();
        } else {
            SpinLockCpuGuard guard(g_pump_lock);
            ok = nb->Init() && nb->IsReady();
        }
        if (!ok) {
            SerialLogger::Log("[AudioServer] UseBackend: "); SerialLogger::Log(name); SerialLogger::Log(" not usable\r\n");
            return false;
        }
    }
    SpinLockCpuGuard guard(g_pump_lock);
    AudioBackend* old = g_active;
    if (old == nb) return true;
    g_active = nb;
    g_idle_pending = false; g_idle_first = true;
    if (old && old->IsReady()) { g_scrub_be = old; g_scrub_first = true; }
    SerialLogger::Log("[AudioServer] Active backend now: "); SerialLogger::Log(nb->Name()); SerialLogger::Log("\r\n");
    return true;
}
const char* ActiveBackendName() { return g_active ? g_active->Name() : "(none)"; }
// an explicit `audio use` / output picker wins over the automatic follows.
//
void NoteUserChoice() { g_user_choice = true; }
bool HotplugFollowAllowed() { return !g_user_choice; }
int BackendCount() { return g_backend_count; }
AudioBackend* BackendAt(int index) {
    if (index < 0 || index >= g_backend_count) return nullptr;
    return g_backends[index];
}

void Init() {
    // Allocator and mixer first.  Both are idempotent.
    AudioDMA::Init();
    AudioMixer::Init();

    // Sort by priority (insertion sort - n <= 8).
    for (int i = 1; i < g_backend_count; i++) {
        for (int j = i; j > 0; j--) {
            int pa = BackendPriority(g_backends[j-1]->Name());
            int pb = BackendPriority(g_backends[j]->Name());
            if (pb < pa) {
                AudioBackend* t = g_backends[j-1];
                g_backends[j-1] = g_backends[j];
                g_backends[j]   = t;
            } else break;
        }
    }

    // Try each in priority order.
    for (int i = 0; i < g_backend_count; i++) {
        AudioBackend* be = g_backends[i];
        SerialLogger::Log("[AudioServer] Probing backend: ");
        SerialLogger::Log(be->Name());
        SerialLogger::Log("...\r\n");
        if (be->Init() && be->IsReady()) {
            g_active = be;
            SerialLogger::Log("[AudioServer] Active backend: ");
            SerialLogger::Log(be->Name());
            SerialLogger::Log(" @ ");
            SerialLogger::LogDec((int)be->SampleRate());
            SerialLogger::Log(" Hz\r\n");
            UsbAudio::NoteAudioUp();
            return;
        }
    }
    UsbAudio::NoteAudioUp();
    SerialLogger::Log("[AudioServer] No usable audio backend!\r\n");
}

void Tick() {
    if (!g_active) return;
    if (g_scrub_be) {
        bool more = g_scrub_be->Idle(g_scrub_first);
        g_scrub_first = false;
        if (!more) g_scrub_be = nullptr;
    }
    // nothing playing -> touch NO audio hardware. polling the backend's status
    // / DMA-position registers on every 10ms tick while silent was pure VM-exit
    // overhead on VMware (each in/out traps). the DMA engine idles fine and the
    // next OpenStream re-kicks it.
    if (AudioMixer::ActiveStreamCount() == 0) {
        g_stat_prev_ms = 0;
        // streams just ended: let a cyclic-dma backend blank its ring (a bounded
        // number of ticks) instead of replaying the last ~0.7 s forever.
        if (g_idle_pending) {
            g_idle_pending = g_active->Idle(g_idle_first);
            g_idle_first = false;
        }
        return;
    }
    g_idle_pending = true;
    g_idle_first = true;
    uint32_t gap = 0;
    const uint32_t nowp = Timer::GetRealMs();
    {   // pump cadence stats (calls + longest gap while streams were live) for the audiotest gate
        if (g_stat_prev_ms) {
            gap = nowp - g_stat_prev_ms;
            if (gap > g_stat_max_gap) g_stat_max_gap = gap;
        }
        g_stat_prev_ms = nowp;
        g_stat_calls++;
    }
    // refresh the backend's hardware queue depth and run codec housekeeping once here (a
    // single i/o-port read), then mix against a local estimate so the loop does no further
    // port i/o. reading it on every loop would cause a vm-exit storm under vmware.
    g_active->Tick();
    uint32_t q = g_active->QueuedFrames();
    const uint32_t target = g_target_frames = target_frames(gap, nowp);
    const uint32_t block = g_audio_lowlat ? g_active->BlockFrames() : AudioMixer::PERIOD_FRAMES;
    for (int i = 0; i < 80 && q < target; i++) {
        // silence is mixed in only when it is due: a stream whose next piece is still on
        // its way is waited for as long as the card has half of its queue left
        if (g_audio_lowlat && q > target / 2 && AudioMixer::Waiting(block)) break;
        if (AudioMixer::Tick(block) == 0) break;
        g_periods_submitted++;
        g_frames_submitted += block;
        q += block;                       // Submit() queued one more
    }
    g_last_pump_ms = Timer::GetRealMs();
}

static void meter_tick();   // further down, beside the capture code

void LockedTick() {
    meter_tick();
    SpinLockCpuGuard guard(g_pump_lock);
    Tick();
}

bool RestartActive() {
    AudioBackend* be = g_active;
    if (!be) {
        // cold start: Init probes every backend, and the usb probe's Start() takes
        // the pump lock itself, so Init cannot be wrapped in it. no pump runs
        // without an active backend anyway.
        Init();
        return g_active != nullptr;
    }
    if (name_eq(be->Name(), "usbaudio")) {
        // usb Close/Start take the pump lock around their own state; hold
        // nothing here so they can.
        if (UsbAudio::Restart()) return true;
        // the device may have gone away: probe the rest so a restart still
        // brings sound back on the built-in codec.
        static const char* const fb[] = { "hda", "ac97", "sb16", "pcspk" };
        for (unsigned i = 0; i < sizeof(fb) / sizeof(fb[0]); i++)
            if (UseBackend(fb[i])) return true;
        return false;
    }
    // the pump does not run under kls, so the bring-up of the active backend's controller and codec
    // excludes it explicitly. A pump Tick or Submit during Stop or Init would touch half-torn-down
    // state.
    SpinLockCpuGuard guard(g_pump_lock);
    if (name_eq(be->Name(), "hda")) return HDAudio::Restart();
    be->Stop();
    return be->Init() && be->IsReady();
}

int StopAllStreams() {
    SpinLockCpuGuard guard(g_pump_lock);
    return AudioMixer::StopAll();
}

// expose the pump lock so pulse's pacing pass (bsp audio process) can make
// its per-stream check + stats read + request accounting atomic vs stream
// create/close arriving in client syscall context on other cpus.
Spinlock& PumpLock() { return g_pump_lock; }

void TickFromTimer() {
    // a no-op: running the mixer pump from the irq0 tick with interrupts off disturbed
    // firefox startup timing. the symbol stays so the scheduler call site and header remain
    // stable; the audio process pump is the only pump.
}

void PauseStream(AudioMixer::StreamID id, bool paused) {
    SpinLockCpuGuard guard(g_pump_lock);
    AudioMixer::SetPaused(id, paused);
}

// one-shot tone synthesis
//
// Generates a 16-bit signed mono sine using a precomputed 256-entry
// quarter-table; the mixer will resample + upmix as needed.

static const int16_t kSineTable[256] = {
       0,    201,    402,    603,    803,   1004,   1205,   1405,
    1605,   1805,   2005,   2205,   2404,   2602,   2801,   2998,
    3196,   3393,   3589,   3785,   3980,   4175,   4369,   4562,
    4755,   4946,   5137,   5327,   5516,   5704,   5891,   6077,
    6261,   6444,   6626,   6807,   6987,   7165,   7341,   7517,
    7691,   7863,   8034,   8204,   8371,   8537,   8702,   8865,
    9026,   9185,   9343,   9498,   9651,   9803,   9953,  10100,
   10245,  10388,  10530,  10668,  10805,  10940,  11072,  11202,
   11329,  11455,  11577,  11697,  11815,  11930,  12043,  12153,
   12260,  12365,  12467,  12567,  12663,  12757,  12848,  12937,
   13022,  13105,  13185,  13262,  13336,  13407,  13475,  13540,
   13602,  13662,  13718,  13771,  13822,  13869,  13913,  13955,
   13993,  14028,  14060,  14089,  14115,  14138,  14157,  14174,
   14188,  14198,  14206,  14210,  14211,  14210,  14206,  14198,
   14188,  14174,  14157,  14138,  14115,  14089,  14060,  14028,
   13993,  13955,  13913,  13869,  13822,  13771,  13718,  13662,
   13602,  13540,  13475,  13407,  13336,  13262,  13185,  13105,
   13022,  12937,  12848,  12757,  12663,  12567,  12467,  12365,
   12260,  12153,  12043,  11930,  11815,  11697,  11577,  11455,
   11329,  11202,  11072,  10940,  10805,  10668,  10530,  10388,
   10245,  10100,   9953,   9803,   9651,   9498,   9343,   9185,
    9026,   8865,   8702,   8537,   8371,   8204,   8034,   7863,
    7691,   7517,   7341,   7165,   6987,   6807,   6626,   6444,
    6261,   6077,   5891,   5704,   5516,   5327,   5137,   4946,
    4755,   4562,   4369,   4175,   3980,   3785,   3589,   3393,
    3196,   2998,   2801,   2602,   2404,   2205,   2005,   1805,
    1605,   1405,   1205,   1004,    803,    603,    402,    201,
       0,   -201,   -402,   -603,   -803,  -1004,  -1205,  -1405,
   -1605,  -1805,  -2005,  -2205,  -2404,  -2602,  -2801,  -2998,
   -3196,  -3393,  -3589,  -3785,  -3980,  -4175,  -4369,  -4562,
   -4755,  -4946,  -5137,  -5327,  -5516,  -5704,  -5891,  -6077,
   -6261,  -6444,  -6626,  -6807,  -6987,  -7165,  -7341,  -7517,
};
// we store only one half-period on purpose. PlayTone uses a modulo and a sign flip to reach the
// lower half. The table above holds one full period of sin(2pi*i/256) * 14210, roughly.

void PlayTone(int freq_hz, int duration_ms, int vol) {
    if (freq_hz < 30 || freq_hz > 20000) return;
    if (duration_ms <= 0 || duration_ms > 30000) return;

    constexpr uint32_t RATE = AudioMixer::INTERNAL_RATE;
    AudioMixer::StreamID id =
        AudioServer::OpenStreamEx("System sounds", "beep",
                                  AudioFormat::FMT_S16_LE, RATE, 1);
    if (id == AudioMixer::INVALID_STREAM) return;
    AudioMixer::SetVolume(id, vol);

    // Phase increment in 16.16 fixed point.
    uint32_t phase_inc = (static_cast<uint64_t>(freq_hz) * 256ull * 65536ull) / RATE;
    uint32_t phase = 0;
    uint32_t total_frames = static_cast<uint32_t>((RATE * duration_ms) / 1000);

    // Write in chunks of 1024 frames so the mixer can pull periods as
    // we go (avoid blocking the kernel for the whole tone duration).
    static int16_t chunk[1024];
    uint32_t remaining = total_frames;

    // Linear attack/release envelope (5 ms each) to avoid clicks.
    uint32_t env_len = (RATE * 5) / 1000;
    uint32_t emitted = 0;

    while (remaining > 0) {
        uint32_t this_chunk = remaining < 1024 ? remaining : 1024;
        for (uint32_t i = 0; i < this_chunk; i++) {
            int16_t s = kSineTable[(phase >> 16) & 0xFF];
            // envelope
            uint32_t pos = emitted + i;
            int32_t  env = 32767;
            if (pos < env_len) env = (int32_t)((pos * 32767ull) / env_len);
            else if (pos > total_frames - env_len)
                env = (int32_t)(((total_frames - pos) * 32767ull) / env_len);
            if (env < 0) env = 0;
            chunk[i] = (int16_t)((s * env) >> 15);
            phase += phase_inc;
        }
        WriteStream(id, chunk, this_chunk);
        emitted   += this_chunk;
        remaining -= this_chunk;
    }
    DrainStream(id);
}

void Beep() { PlayTone(880, 60, 60); }

} // namespace AudioServer

// C++-name proxy for the legacy Audio::Beep() forwarder
//
// Defined as a free function so audio.cpp doesn't need to pull in the
// full AudioServer header (it lives in the legacy SB16 implementation
// translation unit and is compiled with -mno-sse just like everything
// else).
extern "C++" void __audio_server_play_tone_proxy(int hz, int ms, int vol) {
    AudioServer::PlayTone(hz, ms, vol);
}

namespace AudioServer {

bool PlayPCM(const void* pcm, uint32_t bytes,
             AudioFormat::SampleFormat fmt, uint32_t rate, int channels) {
    if (!pcm || bytes == 0) return false;
    AudioMixer::StreamID id = OpenStream("pcm", fmt, rate, channels);
    if (id == AudioMixer::INVALID_STREAM) return false;
    uint32_t frame_bytes = AudioFormat::FrameSize(fmt, channels);
    if (frame_bytes == 0) { CloseStream(id); return false; }
    uint32_t frames = bytes / frame_bytes;
    WriteStream(id, pcm, frames);
    DrainStream(id);
    return true;
}

bool PlayBuffer(const int16_t* pcm, size_t samples,
                uint32_t sampleRate, uint8_t channels) {
    if (!pcm || samples == 0) return false;
    // `samples` counts every interleaved int16 across all channels, so the
    // byte count is just samples * 2.  forward to PlayPCM as s16 le.
    uint32_t bytes = (uint32_t)(samples * sizeof(int16_t));
    return PlayPCM(pcm, bytes, AudioFormat::FMT_S16_LE, sampleRate, (int)channels);
}

// every stream entry point serializes against the pump: pulse writes arrive
// in the client's syscall context on ANY cpu, and unlocked ring updates
// racing the mixer tick tore rd/wr/count (audible clicks + lost audio).
AudioMixer::StreamID OpenStream(const char* name,
                                AudioFormat::SampleFormat fmt,
                                uint32_t rate, int channels) {
    SpinLockCpuGuard guard(g_pump_lock);
    return AudioMixer::Open(name, fmt, rate, channels);
}
AudioMixer::StreamID OpenStreamEx(const char* app, const char* name,
                                  AudioFormat::SampleFormat fmt,
                                  uint32_t rate, int channels) {
    SpinLockCpuGuard guard(g_pump_lock);
    return AudioMixer::OpenEx(app, name, fmt, rate, channels);
}
uint32_t WriteStream(AudioMixer::StreamID id, const void* src, uint32_t frames) {
    SpinLockCpuGuard guard(g_pump_lock);
    return AudioMixer::Write(id, src, frames);
}
void CloseStream(AudioMixer::StreamID id) {
    SpinLockCpuGuard guard(g_pump_lock);
    AudioMixer::Close(id);
}
void DrainStream(AudioMixer::StreamID id) {
    SpinLockCpuGuard guard(g_pump_lock);
    AudioMixer::Drain(id);
}
int ReleaseStreamsOf(uint32_t pid) {
    SpinLockCpuGuard guard(g_pump_lock);
    return AudioMixer::CloseOwnedBy(pid);
}

// microphone capture. One HDA source fills a shared S16LE 48000 Hz stereo ring, with head and tail
// positions. Each record stream has its own cursor and converts whole fragments outside the pump lock.
// Bytes are never shifted per frame.
namespace {
constexpr int kMaxCaptures = 8;
constexpr uint32_t kSrcFrames = 8192;   // 32 KB ring, ~170 ms stereo s16
struct CaptureStream {
    bool     used;
    int      id;
    uint64_t cursor;
    uint64_t frames_out;
};
CaptureStream g_caps[kMaxCaptures] = {};
int      g_cap_next_id = 1;
int      g_cap_refs = 0;
bool     g_src_hw = false;
int16_t  g_src_ring[kSrcFrames * 2];    // interleaved L,R source frames
uint64_t g_src_write = 0;
uint8_t  g_pump_raw[4096];              // HDA read scratch, not on the stack
int      g_cap_vol = 100;
int      g_cap_level = 0;
uint64_t g_cap_level_ms = 0;
uint64_t g_meter_until = 0;             // a meter wants the microphone open till then
CaptureID g_meter_id = INVALID_CAPTURE;
int      g_meter_busy = 0;

static CaptureStream* find_cap_locked(CaptureID id) {
    for (int i = 0; i < kMaxCaptures; i++)
        if (g_caps[i].used && g_caps[i].id == id) return &g_caps[i];
    return nullptr;
}

static void capture_pump_locked() {
    if (!g_src_hw) return;
    if (!HDAudio::IsCapturing()) {
        if (!HDAudio::StartCapture()) return;
    }
    for (int n = 0; n < 8; n++) {
        uint32_t got = HDAudio::ReadCapture(g_pump_raw, (uint32_t)sizeof(g_pump_raw));
        if (got < 4) break;
        uint32_t frames = got / 4;
        const int16_t* src = (const int16_t*)g_pump_raw;
        const int vol = g_cap_vol;
        int peak = 0;
        for (uint32_t i = 0; i < frames; i++) {
            uint32_t idx = (uint32_t)(g_src_write % kSrcFrames);
            const int l = (int)src[i * 2] * vol / 100, r = (int)src[i * 2 + 1] * vol / 100;
            g_src_ring[idx * 2]     = (int16_t)l;
            g_src_ring[idx * 2 + 1] = (int16_t)r;
            const int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
            if (al > peak) peak = al;
            if (ar > peak) peak = ar;
            g_src_write++;
        }
        // the meter's scale is the square root of the amplitude, so talking shows
        uint32_t sq = (uint32_t)peak * 10000u / 32767u;
        int lv = 0; while ((uint32_t)(lv + 1) * (lv + 1) <= sq && lv < 100) lv++;
        const uint64_t ms = Timer::GetRealMs64();
        if (lv >= g_cap_level || ms - g_cap_level_ms > 60) { g_cap_level = lv; g_cap_level_ms = ms; }
        if (got < (uint32_t)sizeof(g_pump_raw)) break;
    }
}

static void capture_put_sample(uint8_t*& dst, AudioFormat::SampleFormat fmt, int32_t s16) {
    int32_t can = (int32_t)s16 << 8;
    switch (fmt) {
        case AudioFormat::FMT_U8:
            *dst++ = AudioFormat::ClampToU8(can);
            break;
        case AudioFormat::FMT_S16_LE: {
            int16_t v = AudioFormat::ClampToS16(can);
            uint16_t u = (uint16_t)v;
            *dst++ = (uint8_t)(u & 0xFF);
            *dst++ = (uint8_t)(u >> 8);
            break;
        }
        case AudioFormat::FMT_S24_LE: {
            uint8_t tmp[3];
            AudioFormat::ClampToS24(can, tmp);
            *dst++ = tmp[0]; *dst++ = tmp[1]; *dst++ = tmp[2];
            break;
        }
        case AudioFormat::FMT_S32_LE: {
            int32_t v = AudioFormat::ClampToS32(can);
            uint32_t u = (uint32_t)v;
            *dst++ = (uint8_t)(u & 0xFF);
            *dst++ = (uint8_t)((u >> 8) & 0xFF);
            *dst++ = (uint8_t)((u >> 16) & 0xFF);
            *dst++ = (uint8_t)(u >> 24);
            break;
        }
        case AudioFormat::FMT_F32_LE: {
            uint32_t u = AudioFormat::ClampToF32Bits(can);
            *dst++ = (uint8_t)(u & 0xFF);
            *dst++ = (uint8_t)((u >> 8) & 0xFF);
            *dst++ = (uint8_t)((u >> 16) & 0xFF);
            *dst++ = (uint8_t)(u >> 24);
            break;
        }
        default:
            *dst++ = 0; *dst++ = 0;
            break;
    }
}
} // namespace

bool CaptureAvailable() { return HDAudio::CaptureAvailable(); }

int  CaptureVolume() { return g_cap_vol; }
void SetCaptureVolume(int pct) { g_cap_vol = pct < 0 ? 0 : (pct > 100 ? 100 : pct); }
void MeterPoke() { __atomic_store_n(&g_meter_until, Timer::GetRealMs64() + 1000, __ATOMIC_RELAXED); }
int  CaptureLevel() {
    // signed: the pump may run on a cpu whose clock is a few ms ahead
    return (int64_t)(Timer::GetRealMs64() - g_cap_level_ms) < 300 ? g_cap_level : 0;
}

CaptureID CaptureOpen(AudioFormat::SampleFormat fmt, uint32_t rate, int channels) {
    SpinLockCpuGuard guard(g_pump_lock);
    (void)fmt; (void)rate; (void)channels;
    if (!HDAudio::CaptureAvailable()) return INVALID_CAPTURE;
    int slot = -1;
    for (int i = 0; i < kMaxCaptures; i++) if (!g_caps[i].used) { slot = i; break; }
    if (slot < 0) return INVALID_CAPTURE;
    if (g_cap_refs == 0) {
        for (uint32_t i = 0; i < kSrcFrames * 2; i++) g_src_ring[i] = 0;
        g_src_write = 0;
        if (!HDAudio::StartCapture()) return INVALID_CAPTURE;
        g_src_hw = true;
    }
    CaptureStream& c = g_caps[slot];
    c.used = true;
    c.id = g_cap_next_id++;
    if (c.id <= 0) c.id = g_cap_next_id++;
    c.cursor = g_src_write;
    c.frames_out = 0;
    g_cap_refs++;
    SerialLogger::Log("[AudioServer] capture open id="); SerialLogger::LogDec(c.id);
    SerialLogger::Log(" refs="); SerialLogger::LogDec(g_cap_refs);
    SerialLogger::Log("\r\n");
    return c.id;
}

uint32_t CaptureAvailLocked(CaptureID id) {
    CaptureStream* c = find_cap_locked(id);
    if (!c) return 0;
    capture_pump_locked();
    const uint64_t n = g_src_write > c->cursor ? g_src_write - c->cursor : 0;
    return (uint32_t)(n > kSrcFrames ? kSrcFrames : n);
}

uint32_t CaptureReadRawLocked(CaptureID id, int16_t* out, uint32_t max_frames) {
    if (!out || max_frames == 0) return 0;
    CaptureStream* c = find_cap_locked(id);
    if (!c) return 0;
    capture_pump_locked();
    if (c->cursor > g_src_write) c->cursor = g_src_write;
    uint64_t avail = g_src_write - c->cursor;
    if (avail > kSrcFrames) {
        c->cursor = g_src_write - kSrcFrames;
        avail = kSrcFrames;
    }
    uint32_t n = (uint32_t)(avail < max_frames ? avail : max_frames);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = (uint32_t)(c->cursor % kSrcFrames);
        out[i * 2]     = g_src_ring[idx * 2];
        out[i * 2 + 1] = g_src_ring[idx * 2 + 1];
        c->cursor++;
    }
    c->frames_out += n;
    return n;
}

void CaptureConvert(const int16_t* src, uint32_t src_frames, void* out, uint32_t out_frames,
                    AudioFormat::SampleFormat fmt, int channels, uint32_t rate,
                    uint32_t* acc, int16_t* cur_l, int16_t* cur_r) {
    uint8_t* dst = (uint8_t*)out;
    uint32_t si = 0;
    uint32_t a = acc ? *acc : 0;
    int16_t cl = cur_l ? *cur_l : 0;
    int16_t cr = cur_r ? *cur_r : 0;
    if (rate == 0) rate = 48000;
    for (uint32_t i = 0; i < out_frames; i++) {
        a += 48000u;
        while (a >= rate) {
            a -= rate;
            if (src && si < src_frames) {
                cl = src[si * 2];
                cr = src[si * 2 + 1];
                si++;
            } else {
                cl = 0; cr = 0;
            }
        }
        if (channels == 1) {
            int32_t m = ((int32_t)cl + (int32_t)cr) / 2;
            capture_put_sample(dst, fmt, m);
        } else {
            for (int ch = 0; ch < channels; ch++) {
                int32_t v = (ch & 1) ? (int32_t)cr : (int32_t)cl;
                capture_put_sample(dst, fmt, v);
            }
        }
    }
    if (acc) *acc = a;
    if (cur_l) *cur_l = cl;
    if (cur_r) *cur_r = cr;
}

void CaptureClose(CaptureID id) {
    SpinLockCpuGuard guard(g_pump_lock);
    CaptureStream* c = find_cap_locked(id);
    if (!c) return;
    SerialLogger::Log("[AudioServer] capture close id="); SerialLogger::LogDec(c->id);
    SerialLogger::Log(" frames="); SerialLogger::LogDec((int)(c->frames_out & 0x7FFFFFFF));
    SerialLogger::Log("\r\n");
    c->used = false;
    c->id = 0;
    if (g_cap_refs > 0) g_cap_refs--;
    bool any = false;
    for (int i = 0; i < kMaxCaptures; i++) if (g_caps[i].used) any = true;
    if (!any) {
        if (g_src_hw) HDAudio::StopCapture();
        g_src_hw = false;
        for (uint32_t i = 0; i < kSrcFrames * 2; i++) g_src_ring[i] = 0;
        g_src_write = 0;
    }
}

bool CaptureActive() {
    SpinLockCpuGuard guard(g_pump_lock);
    for (int i = 0; i < kMaxCaptures; i++) if (g_caps[i].used) return true;
    return false;
}

// opens the microphone while a meter is watched, reads it, closes it again.
static void meter_tick() {
    if (g_meter_id < 0 && !__atomic_load_n(&g_meter_until, __ATOMIC_RELAXED)) return;
    if (__atomic_exchange_n(&g_meter_busy, 1, __ATOMIC_ACQUIRE)) return;
    const uint64_t now = Timer::GetRealMs64();
    const bool want = now < __atomic_load_n(&g_meter_until, __ATOMIC_RELAXED);
    static uint64_t tried = 0;
    if (want && g_meter_id < 0 && now - tried > 1000) {
        tried = now;
        g_meter_id = CaptureOpen(AudioFormat::FMT_S16_LE, 48000, 2);
    } else if (!want) {
        if (g_meter_id >= 0) CaptureClose(g_meter_id);
        g_meter_id = INVALID_CAPTURE;
        tried = 0;
        __atomic_store_n(&g_meter_until, (uint64_t)0, __ATOMIC_RELAXED);
    }
    if (g_meter_id >= 0) { SpinLockCpuGuard guard(g_pump_lock); capture_pump_locked(); }
    __atomic_store_n(&g_meter_busy, 0, __ATOMIC_RELEASE);
}

ServerStatus GetStatus() {
    ServerStatus s{};
    s.backend_name           = ActiveBackendName();
    s.backend_ready          = g_active && g_active->IsReady();
    s.backend_rate           = g_active ? g_active->SampleRate() : 0;
    s.active_streams         = AudioMixer::ActiveStreamCount();
    s.master_volume          = AudioMixer::GetMasterVolume();
    s.master_muted           = AudioMixer::GetMasterMute();
    s.total_periods_submitted= g_periods_submitted;
    return s;
}

void Dump() {
    SerialLogger::Log("[AudioServer] backend=");
    SerialLogger::Log(ActiveBackendName());
    SerialLogger::Log(" registered=");
    SerialLogger::LogDec(g_backend_count);
    SerialLogger::Log(" periods_submitted=");
    SerialLogger::LogDec((int)g_periods_submitted);
    SerialLogger::Log("\r\n");
    AudioMixer::Dump();
}

} // namespace AudioServer
