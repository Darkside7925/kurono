//  kurono os - software audio mixer (implementation)
#include "audio_mixer.h"
#include "audio_backend.h"
#include "audio_format.h"
#include "serial.h"
#include "timer.h"
#include "../kernel/types.h"
#include "../kernel/heap.h"
#include "../proc/scheduler.h"
#include "../system/ui_config.h"

bool g_mix_ramps = true;     // kurono.mixramp=0: gain steps at period edges as before
bool g_mix_curve = true;     // kurono.volcurve=linear: the master level is the raw amplitude
bool g_mix_stateful_rs = true;   // kurono.mixrs=0 uses the per-chunk ResampleLinear instead.

namespace AudioMixer {

using AudioFormat::MixSample;

struct Stream {
    char     name[24];
    char     app[32];      // app group for the mixer rows (Firefox, ...) (mixer)
    StreamState state;

    AudioFormat::SampleFormat src_fmt;
    uint32_t src_rate;
    int      src_channels;

    int      volume_pct;
    int      pan;
    bool     muted;

    // Smoothed gain values in q15 - updated once per period so per-stream
    // volume / pan changes don't click.  Target values are derived from
    // volume_pct + pan; smoothing is a one-pole filter with ~4 ms tau.
    int32_t  cur_lg_q15;
    int32_t  cur_rg_q15;

    int32_t  fade_gain;        // q15, 32768 == 1.0
    int32_t  fade_total;
    int32_t  fade_remaining;

    // who opened the slot and when, for the slot-owner dump when the table
    // is full: the scheduler pid of the opening task (a pulse client's
    // thread, the desktop for the media player, 0 before the scheduler).
    uint32_t owner_pid;
    uint32_t open_ms;
    // bumped on every open; the StreamID handed out is slot + MAX_STREAMS *
    // gen, so a stale id (a close after the slot was freed and reused) no
    // longer hits the new owner's stream.
    uint32_t gen;

    // stateful resampler (kurono.mixrs): phase in 32.32 source frames past
    // rs_prev, the previous write's last frame, so interpolation runs across
    // write boundaries instead of restarting (and dropping a frame) per chunk.
    uint64_t  rs_pos;
    MixSample rs_prev[INTERNAL_CHANNELS];
    bool      rs_have_prev;

    uint32_t  prebuf;          // frames to collect before playing starts, 0 = none
    bool      prebuffering;
    bool      lowlat;
    bool      starved;         // ran dry and nothing came since
    uint32_t  last_write_ms;

    MixSample ring[STREAM_RING_FRAMES * INTERNAL_CHANNELS];
    uint32_t  rd;
    uint32_t  wr;
    uint32_t  count;

    StreamStats stats;
};

// the 16 stream slots carry a 683 ms ring each (~4 mb total). nothing is
// allocated until the first stream is opened, and the table is returned to the
// heap once the last stream is gone; an idle desktop pays nothing for audio.
static Stream* g_streams = nullptr;
static int    g_active_count = 0;

static Stream* EnsureStreams() {
    if (g_streams) return g_streams;
    Stream* t = (Stream*)KernelHeap::Alloc(sizeof(Stream) * MAX_STREAMS);
    if (!t) return nullptr;
    memset(t, 0, sizeof(Stream) * MAX_STREAMS);
    for (int i = 0; i < MAX_STREAMS; i++) {
        t[i].state = STREAM_FREE;
        t[i].volume_pct = 100;
        t[i].cur_lg_q15 = 32768;
        t[i].cur_rg_q15 = 32768;
        t[i].fade_gain = 32768;
    }
    g_streams = t;
    return g_streams;
}

// last stream closed: give the stream table back. only called from the entry
// points below, never from inside a loop over the table.
static void ReleaseStreamsIfIdle() {
    if (!g_streams || g_active_count > 0) return;
    KernelHeap::Free(g_streams);
    g_streams = nullptr;
}

static int     g_master_volume = 80;
static bool    g_master_mute   = false;
static int32_t g_eq_bass   = 4096;
static int32_t g_eq_mid    = 4096;
static int32_t g_eq_treble = 4096;
static bool    g_limiter_on= true;
static bool    g_initialised = false;

constexpr int32_t kAlphaLow_q15  = 1058;
constexpr int32_t kAlphaHigh_q15 = 13327;

static MixSample g_lp_state_low[INTERNAL_CHANNELS]  = {};
static MixSample g_lp_state_high[INTERNAL_CHANNELS] = {};

static inline MixSample EqProcess(int ch, MixSample s) {
    int32_t diff_low  = s - g_lp_state_low[ch];
    g_lp_state_low[ch] += static_cast<MixSample>((diff_low * kAlphaLow_q15) >> 15);
    int32_t bass = g_lp_state_low[ch];

    int32_t diff_high = s - g_lp_state_high[ch];
    g_lp_state_high[ch] += static_cast<MixSample>((diff_high * kAlphaHigh_q15) >> 15);
    int32_t lp_high = g_lp_state_high[ch];

    int32_t mid    = lp_high - bass;
    int32_t treble = s - lp_high;

    int64_t out = (static_cast<int64_t>(bass)   * g_eq_bass   +
                   static_cast<int64_t>(mid)    * g_eq_mid    +
                   static_cast<int64_t>(treble) * g_eq_treble) >> 12;
    if (out > AudioFormat::kMixMax) out = AudioFormat::kMixMax;
    if (out < AudioFormat::kMixMin) out = AudioFormat::kMixMin;
    return static_cast<MixSample>(out);
}

static int32_t g_limiter_gain_q15 = 32768;

static inline MixSample LimiterProcess(MixSample s) {
    int32_t mag = s < 0 ? -s : s;
    if (mag > AudioFormat::kMixMax) {
        int32_t need = (static_cast<int64_t>(AudioFormat::kMixMax) << 15) / mag;
        if (need < g_limiter_gain_q15) g_limiter_gain_q15 = need;
    } else if (g_limiter_gain_q15 < 32768) {
        g_limiter_gain_q15 += (32768 - g_limiter_gain_q15) >> 9;
        if (g_limiter_gain_q15 > 32768) g_limiter_gain_q15 = 32768;
    }
    return static_cast<MixSample>((static_cast<int64_t>(s) * g_limiter_gain_q15) >> 15);
}

void Init() {
    if (g_initialised) return;
    for (int c = 0; c < INTERNAL_CHANNELS; c++) {
        g_lp_state_low[c]  = 0;
        g_lp_state_high[c] = 0;
    }
    g_limiter_gain_q15 = 32768;
    g_active_count = 0;
    g_initialised = true;
    SerialLogger::Log("[AudioMixer] Init: ");
    SerialLogger::LogDec(MAX_STREAMS);
    SerialLogger::Log(" stream slots, period=");
    SerialLogger::LogDec(PERIOD_FRAMES);
    SerialLogger::Log(" frames, internal=");
    SerialLogger::LogDec(INTERNAL_RATE);
    SerialLogger::Log(" Hz stereo\r\n");
}

// resolve a StreamID to its live slot, or nullptr if the id is invalid or
// stale (its slot was freed and handed to another opener since).
static Stream* Lookup(StreamID id) {
    if (id < 0 || !g_streams) return nullptr;
    int slot = id % MAX_STREAMS;
    Stream* s = &g_streams[slot];
    if ((uint32_t)(id / MAX_STREAMS) != s->gen) return nullptr;
    return s;
}

static void FreeSlot(Stream* s) {
    if (s->state == STREAM_FREE) return;
    s->state = STREAM_FREE;
    s->count = 0;
    s->rd = s->wr = 0;
    g_active_count--;
}

static int FindFreeSlot() {
    if (!g_streams) return -1;
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (g_streams[i].state == STREAM_FREE) return i;
    }
    // table full: a fading or draining stream is already on its way out
    // (its owner gave it up), so a live open wins over its tail. this is
    // what keeps the table usable when the backend stops pulling, because
    // only Tick() retires those states.
    for (int i = 0; i < MAX_STREAMS; i++) {
        StreamState st = g_streams[i].state;
        if (st == STREAM_FADING || st == STREAM_DRAINING) {
            FreeSlot(&g_streams[i]);
            return i;
        }
    }
    return -1;
}

static char StateChar(StreamState st) {
    switch (st) {
        case STREAM_PLAYING:  return 'P';
        case STREAM_PAUSED:   return 'Z';
        case STREAM_FADING:   return 'F';
        case STREAM_DRAINING: return 'D';
        default:              return '-';
    }
}

// one line naming every slot holder, logged when an open finds the table
// full: slot:name/pid/state/age_s/ring_frames.
static void DumpOwnersLine() {
    uint32_t now = Timer::GetRealMs();
    SerialLogger::Log("[AudioMixer] slots full:");
    for (int i = 0; i < MAX_STREAMS; i++) {
        Stream* s = &g_streams[i];
        if (s->state == STREAM_FREE) continue;
        char st[2] = { StateChar(s->state), 0 };
        SerialLogger::Log(" ");
        SerialLogger::LogDec(i);
        SerialLogger::Log(":");
        SerialLogger::Log(s->name);
        SerialLogger::Log("/");
        SerialLogger::LogDec((int)s->owner_pid);
        SerialLogger::Log("/");
        SerialLogger::Log(st);
        SerialLogger::Log("/");
        SerialLogger::LogDec((int)((now - s->open_ms) / 1000));
        SerialLogger::Log("s/");
        SerialLogger::LogDec((int)s->count);
    }
    SerialLogger::Log("\r\n");
}

// per-app gain/mute table (mixer)
// A small static table (no heap): one entry per app name seen this session.
// Entries outlive their streams so the level is remembered; when the table is
// full, only entries with no live streams may be evicted (live apps <= live
// streams <= MAX_STREAMS == MAX_APPS, so a live row always has a slot).
// Only touched under the audio pump lock (Open/Tick/AudioApps).
struct AppSlot {
    bool     used;
    char     name[32];
    int      volume_pct;
    bool     muted;
    uint32_t last_ms;      // last touch, eviction order
};
static AppSlot g_apps[MAX_APPS];
static bool    g_appmix_enabled = true;   // kurono.appmix=0

static bool StrEq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void CopyApp(char* dst, int cap, const char* app) {
    if (!app || !app[0]) app = "Kui App";
    int i = 0;
    while (i < cap - 1 && app[i]) { dst[i] = app[i]; i++; }
    dst[i] = '\0';
}

// ui.conf key: audio.app.<sanitized-name>.<leaf>. The sanitized name is kept
// short enough that prefix + name + '.' + leaf fits UIConfig's 48-byte key. (mixer)
void AppConfigKey(const char* app, const char* leaf, char* out, int cap) {
    static const char* pre = "audio.app.";
    int p = 0;
    for (int i = 0; pre[i] && p < cap - 1; i++) out[p++] = pre[i];
    int sn = 0;
    char s[29];
    for (int i = 0; app && app[i] && sn < (int)sizeof(s) - 1; i++) {
        char c = app[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-') s[sn++] = c;
        else s[sn++] = '_';
    }
    s[sn] = '\0';
    if (sn == 0) { s[0] = '_'; s[1] = 0; }
    for (int i = 0; s[i] && p < cap - 1; i++) out[p++] = s[i];
    if (p < cap - 1) out[p++] = '.';
    for (int i = 0; leaf && leaf[i] && p < cap - 1; i++) out[p++] = leaf[i];
    out[p] = '\0';
}

static int LiveStreamsFor(const char* app) {
    if (!g_streams || !app) return 0;
    int n = 0;
    for (int i = 0; i < MAX_STREAMS; i++) {
        Stream* s = &g_streams[i];
        if (s->state != STREAM_FREE && StrEq(s->app, app)) n++;
    }
    return n;
}

static AppSlot* FindAppSlot(const char* app) {
    if (!app) return nullptr;
    for (int i = 0; i < MAX_APPS; i++)
        if (g_apps[i].used && StrEq(g_apps[i].name, app)) return &g_apps[i];
    return nullptr;
}

static AppSlot* FindAppOrCreate(const char* app) {
    AppSlot* s = FindAppSlot(app);
    if (s) { s->last_ms = Timer::GetRealMs(); return s; }
    int slot = -1;
    for (int i = 0; i < MAX_APPS; i++) if (!g_apps[i].used) { slot = i; break; }
    if (slot < 0) {
        uint32_t best = 0xFFFFFFFFu;
        for (int i = 0; i < MAX_APPS; i++) {
            if (LiveStreamsFor(g_apps[i].name) > 0) continue;
            if (g_apps[i].last_ms <= best) { best = g_apps[i].last_ms; slot = i; }
        }
        if (slot < 0) return nullptr;
    }
    s = &g_apps[slot];
    memset(s, 0, sizeof(*s));
    s->used = true;
    CopyApp(s->name, (int)sizeof(s->name), app);
    char k[52];
    AppConfigKey(s->name, "volume", k, (int)sizeof(k));
    int v = UIConfig::Int(k, 100);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s->volume_pct = v;
    AppConfigKey(s->name, "mute", k, (int)sizeof(k));
    s->muted = UIConfig::Int(k, 0) != 0;
    s->last_ms = Timer::GetRealMs();
    return s;
}

static void CopyName(Stream* s, const char* name) {
    if (!name) { s->name[0] = '?'; s->name[1] = '\0'; return; }
    int i = 0;
    while (i < 23 && name[i]) { s->name[i] = name[i]; i++; }
    s->name[i] = '\0';
}

StreamID Open(const char* name, AudioFormat::SampleFormat fmt,
              uint32_t sample_rate, int channels) {
    return OpenEx(name, name, fmt, sample_rate, channels);
}

StreamID OpenEx(const char* app, const char* name, AudioFormat::SampleFormat fmt,
                uint32_t sample_rate, int channels) {
    if (!g_initialised) Init();
    if (!EnsureStreams()) return INVALID_STREAM;
    if (channels < 1 || channels > 6 || sample_rate < 4000 || sample_rate > 192000) {
        return INVALID_STREAM;
    }
    int slot = FindFreeSlot();
    if (slot < 0) {
        // rate-limited to one dump a second: a retry loop would otherwise
        // flood the log with the same table.
        static uint32_t s_last_dump_ms = 0;
        uint32_t now = Timer::GetRealMs();
        SerialLogger::Log("[AudioMixer] Open(): no free slots\r\n");
        if (s_last_dump_ms == 0 || now - s_last_dump_ms >= 1000) {
            s_last_dump_ms = now ? now : 1;
            DumpOwnersLine();
        }
        return INVALID_STREAM;
    }
    Stream* s = &g_streams[slot];
    CopyName(s, name);
    CopyApp(s->app, (int)sizeof(s->app), app);
    FindAppOrCreate(s->app);   // remember/restore this app's level (mixer)
    {
        Process* cur = Scheduler::GetCurrentProcess();
        s->owner_pid = cur ? (uint32_t)cur->pid : 0;
        s->open_ms   = Timer::GetRealMs();
    }
    s->state          = STREAM_PLAYING;
    s->src_fmt        = fmt;
    s->src_rate       = sample_rate;
    s->src_channels   = channels;
    s->volume_pct     = 100;
    s->pan            = 0;
    s->muted          = false;
    // Start gain ramps muted so the first period fades up - eliminates
    // the click some apps get when opening a stream while another is
    // playing at full scale.
    // Snap to full gain on Open so transient sounds (taps, beeps) don't
    // start with an audible fade-in.  Volume changes mid-stream still
    // smooth via the per-period glide in Tick().
    s->cur_lg_q15     = 32768;
    s->cur_rg_q15     = 32768;
    s->fade_gain      = 32768;
    s->fade_total     = 0;
    s->fade_remaining = 0;
    s->rd = s->wr = s->count = 0;
    s->stats = {};
    s->rs_pos = 0;
    s->rs_have_prev = false;
    s->prebuf = 0;
    s->prebuffering = false;
    s->lowlat = false;
    s->starved = true;
    s->last_write_ms = 0;
    g_active_count++;
    // keep the id positive and in int range; gen 0 is never handed out.
    s->gen = (s->gen % 0x7FFFFFu) + 1;
    return slot + MAX_STREAMS * (int)s->gen;
}

void Close(StreamID id) {
    Stream* s = Lookup(id);
    if (!s) return;
    if (s->state == STREAM_FREE) return;
    // nothing queued means nothing to fade: free the stream now. a fade that counts down
    // only by frames actually played would never finish on an empty ring (paused, underrun
    // under load, seek drag), leaving it fading forever and leaking the slot.
    if (s->count == 0) { FreeSlot(s); ReleaseStreamsIfIdle(); return; }
    int32_t fade_frames = static_cast<int32_t>((INTERNAL_RATE * 5) / 1000);
    s->state          = STREAM_FADING;
    s->fade_total     = fade_frames;
    s->fade_remaining = fade_frames;
    s->fade_gain      = 32768;
}

int StopAll() {
    int n = 0;
    if (!g_streams) return 0;
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (g_streams[i].state == STREAM_FREE) continue;
        FreeSlot(&g_streams[i]);
        n++;
    }
    ReleaseStreamsIfIdle();
    return n;
}

int CloseOwnedBy(uint32_t pid) {
    if (pid == 0 || !g_streams) return 0;
    int n = 0;
    for (int i = 0; i < MAX_STREAMS; i++) {
        Stream* s = &g_streams[i];
        if (s->state != STREAM_FREE && s->owner_pid == pid) { FreeSlot(s); n++; }
    }
    ReleaseStreamsIfIdle();
    return n;
}

void Drain(StreamID id) {
    Stream* s = Lookup(id);
    if (!s) return;
    if (s->state == STREAM_FREE) return;
    s->state = STREAM_DRAINING;
}

void SetPrebuf(StreamID id, uint32_t frames) {
    Stream* s = Lookup(id);
    if (!s) return;
    if (frames > STREAM_RING_FRAMES / 2) frames = STREAM_RING_FRAMES / 2;
    s->prebuf = frames;
    s->prebuffering = frames > 0;
}

void SetLowLatency(StreamID id, bool on) {
    Stream* s = Lookup(id);
    if (s) s->lowlat = on;
}

static uint32_t g_lowlat_dry = 0;
uint32_t LowLatencyDry() { return g_lowlat_dry; }

bool WantLowLatency() {
    if (!g_streams) return false;
    for (int i = 0; i < MAX_STREAMS; i++) if (g_streams[i].state == STREAM_PLAYING && g_streams[i].lowlat) return true;
    return false;
}

bool Waiting(uint32_t frames) {
    if (!g_streams) return false;
    for (int i = 0; i < MAX_STREAMS; i++) {
        const Stream& s = g_streams[i];
        if (s.state == STREAM_PLAYING && !s.prebuffering && !s.starved && s.count < frames) return true;
    }
    return false;
}

uint32_t TrimTo(StreamID id, uint32_t keep) {
    Stream* s = Lookup(id);
    constexpr uint32_t FADE = 240;                  // 5 ms from the old sound into the new
    if (!s || s->state != STREAM_PLAYING || keep < FADE || s->count <= keep + FADE) return 0;
    const uint32_t drop = s->count - keep;
    for (uint32_t i = 0; i < FADE; i++) {
        const MixSample* a = &s->ring[((s->rd + i) % STREAM_RING_FRAMES) * INTERNAL_CHANNELS];
        MixSample* b = &s->ring[((s->rd + drop + i) % STREAM_RING_FRAMES) * INTERNAL_CHANNELS];
        for (int c = 0; c < INTERNAL_CHANNELS; c++)
            b[c] = (MixSample)(((int64_t)a[c] * (int32_t)(FADE - i) + (int64_t)b[c] * (int32_t)i) / (int32_t)FADE);
    }
    s->rd = (s->rd + drop) % STREAM_RING_FRAMES;
    s->count -= drop;
    s->stats.frames_consumed += drop;
    return drop;
}

void StartNow(StreamID id) {
    Stream* s = Lookup(id);
    if (s) s->prebuffering = false;
}

// drop what is queued. a playing stream keeps 5 ms, faded out, so the cut does not
// click; the dropped frames count as consumed
void Flush(StreamID id) {
    Stream* s = Lookup(id);
    if (!s || s->state == STREAM_FREE || s->state == STREAM_FADING) return;
    uint32_t keep = 0;
    if (g_mix_ramps && s->state == STREAM_PLAYING && !s->prebuffering) keep = s->count < 256 ? s->count : 256;
    for (uint32_t i = 0; i < keep; i++) {
        MixSample* p = &s->ring[((s->rd + i) % STREAM_RING_FRAMES) * INTERNAL_CHANNELS];
        for (int c = 0; c < INTERNAL_CHANNELS; c++) p[c] = (MixSample)(((int64_t)p[c] * (int64_t)(keep - i)) / keep);
    }
    s->stats.frames_consumed += s->count - keep;
    s->count = keep;
    s->wr = (s->rd + keep) % STREAM_RING_FRAMES;
    s->rs_pos = 0;
    s->rs_have_prev = false;
    s->prebuffering = s->prebuf > 0;
}

// linear resampling that keeps its place between writes. y[0] is the
// previous write's last frame, y[k] = in[k-1]; an output at position t (in y
// frames, 32.32) lerps y[floor t] and y[floor t + 1]. returns frames written to
// out; the caller sizes n so the result fits cap.
static uint32_t resample_stateful(Stream* s, uint32_t rate_in, uint32_t rate_out,
                                  const MixSample* in, uint32_t n,
                                  MixSample* out, uint32_t cap) {
    if (n == 0 || rate_in == 0 || rate_out == 0) return 0;
    if (!s->rs_have_prev) {
        for (int c = 0; c < INTERNAL_CHANNELS; c++) s->rs_prev[c] = in[c];
        s->rs_have_prev = true;
        s->rs_pos = 0;
        in += INTERNAL_CHANNELS;
        n--;
        if (n == 0) return 0;
    }
    const uint64_t step = ((uint64_t)rate_in << 32) / rate_out;
    uint32_t o = 0;
    while (o < cap) {
        uint32_t idx = (uint32_t)(s->rs_pos >> 32);
        if (idx >= n) break;
        int64_t w_hi = (int64_t)((s->rs_pos & 0xFFFFFFFFull) >> 16);
        int64_t w_lo = 0x10000 - w_hi;
        const MixSample* a = idx == 0 ? s->rs_prev : in + (idx - 1) * INTERNAL_CHANNELS;
        const MixSample* b = in + idx * INTERNAL_CHANNELS;
        for (int c = 0; c < INTERNAL_CHANNELS; c++)
            out[o * INTERNAL_CHANNELS + c] = (MixSample)(((int64_t)a[c] * w_lo + (int64_t)b[c] * w_hi) >> 16);
        o++;
        s->rs_pos += step;
    }
    // the caller sizes n so the cap is never the stop; if it ever is, drop the
    // rest of this chunk rather than let the phase wrap.
    if (s->rs_pos < ((uint64_t)n << 32)) s->rs_pos = (uint64_t)n << 32;
    s->rs_pos -= (uint64_t)n << 32;
    for (int c = 0; c < INTERNAL_CHANNELS; c++) s->rs_prev[c] = in[(n - 1) * INTERNAL_CHANNELS + c];
    return o;
}

uint32_t Write(StreamID id, const void* src, uint32_t frames) {
    Stream* s = Lookup(id);
    if (!s || !src || frames == 0) return 0;
    if (s->state == STREAM_FREE || s->state == STREAM_FADING ||
        s->state == STREAM_DRAINING) return 0;

    // a pool of two scratch buffers, reused by every Write() call. The mixer is single-threaded:
    // the kernel main loop owns it. The statics avoid a heap allocation on each call.
    static MixSample scratch[2048];
    static MixSample scratch_b[2048];
    constexpr uint32_t SCRATCH_FRAMES = 1024;

    s->last_write_ms = Timer::GetRealMs();
    const uint8_t* in_p   = static_cast<const uint8_t*>(src);
    const uint32_t in_step= AudioFormat::FrameSize(s->src_fmt, s->src_channels);
    uint32_t in_left      = frames;
    uint32_t produced_total = 0;

    while (in_left > 0) {
        uint32_t in_chunk = SCRATCH_FRAMES;
        if (in_chunk > in_left) in_chunk = in_left;
        if (in_chunk * static_cast<uint32_t>(s->src_channels) > 2048) {
            in_chunk = 2048 / static_cast<uint32_t>(s->src_channels);
        }
        // upsampling makes more frames than it reads, so the input is capped to fit the
        // 1024-frame scratch. Without the cap, a 1024-frame mono 44.1 kHz chunk (1114 frames out)
        // loses 90 frames, about 8 percent.
        if (g_mix_stateful_rs && s->src_rate < INTERNAL_RATE) {
            uint32_t max_in = (uint32_t)((uint64_t)(2048 / INTERNAL_CHANNELS - 2) * s->src_rate / INTERNAL_RATE);
            if (max_in < 1) max_in = 1;
            if (in_chunk > max_in) in_chunk = max_in;
        }
        if (in_chunk == 0) break;

        MixSample* cur   = scratch;
        MixSample* other = scratch_b;
        uint32_t   cur_frames = in_chunk;
        int        cur_ch     = s->src_channels;

        AudioFormat::DecodeToCanonical(s->src_fmt, s->src_channels,
                                        in_p, cur, in_chunk);
        if (cur_ch != INTERNAL_CHANNELS) {
            AudioFormat::ConvertChannels(cur_ch, INTERNAL_CHANNELS,
                                          cur, other, cur_frames);
            MixSample* t = cur; cur = other; other = t;
            cur_ch = INTERNAL_CHANNELS;
        }
        (void)cur_ch;
        if (s->src_rate != INTERNAL_RATE && g_mix_stateful_rs) {
            uint32_t cap = 2048 / INTERNAL_CHANNELS;
            cur_frames = resample_stateful(s, s->src_rate, INTERNAL_RATE,
                                           cur, cur_frames, other, cap);
            MixSample* t = cur; cur = other; other = t;
        } else if (s->src_rate != INTERNAL_RATE) {
            uint32_t cap = 2048 / INTERNAL_CHANNELS;
            cur_frames = AudioFormat::ResampleLinear(
                INTERNAL_CHANNELS, s->src_rate, INTERNAL_RATE,
                cur, cur_frames, other, cap);
            MixSample* t = cur; cur = other; other = t;
        }

        // Bulk-copy as many contiguous frames as the ring allows in one
        // go to avoid per-frame modulo.
        uint32_t writable = STREAM_RING_FRAMES - s->count;
        if (writable == 0) { s->stats.overflows++; break; }
        uint32_t to_take = cur_frames < writable ? cur_frames : writable;
        uint32_t first_chunk = STREAM_RING_FRAMES - s->wr;
        if (first_chunk > to_take) first_chunk = to_take;
        // Copy first contiguous segment
        for (uint32_t f = 0; f < first_chunk; f++) {
            MixSample* dst = &s->ring[(s->wr + f) * INTERNAL_CHANNELS];
            dst[0] = cur[f * INTERNAL_CHANNELS + 0];
            dst[1] = cur[f * INTERNAL_CHANNELS + 1];
        }
        // Wrap-around segment
        uint32_t second_chunk = to_take - first_chunk;
        for (uint32_t f = 0; f < second_chunk; f++) {
            MixSample* dst = &s->ring[f * INTERNAL_CHANNELS];
            dst[0] = cur[(first_chunk + f) * INTERNAL_CHANNELS + 0];
            dst[1] = cur[(first_chunk + f) * INTERNAL_CHANNELS + 1];
        }
        s->wr = (s->wr + to_take) % STREAM_RING_FRAMES;
        s->count += to_take;
        s->starved = false;
        s->stats.frames_written += to_take;
        produced_total += to_take;

        if (to_take < cur_frames) {
            // Ring is now full; drop the rest of this chunk.
            s->stats.overflows++;
            in_left = 0;
            break;
        }

        in_p     += in_chunk * in_step;
        in_left  -= in_chunk;
    }
    return produced_total;
}

void SetVolume(StreamID id, int v) {
    Stream* s = Lookup(id);
    if (!s) return;
    if (v < 0) v = 0; if (v > 100) v = 100;
    s->volume_pct = v;
}

void SetPaused(StreamID id, bool paused) {
    Stream* s = Lookup(id);
    if (!s) return;
    // only flip between the two live playback states; fading/draining
    // streams are already on their way out.
    if (paused  && s->state == STREAM_PLAYING) s->state = STREAM_PAUSED;
    if (!paused && s->state == STREAM_PAUSED)  s->state = STREAM_PLAYING;
}
int GetVolume(StreamID id) {
    Stream* s = Lookup(id);
    if (!s) return 0;
    return s->volume_pct;
}
void SetPan(StreamID id, int p) {
    Stream* s = Lookup(id);
    if (!s) return;
    if (p < -100) p = -100; if (p > 100) p = 100;
    s->pan = p;
}
void SetMute(StreamID id, bool m) {
    Stream* s = Lookup(id);
    if (!s) return;
    s->muted = m;
}
bool IsActive(StreamID id) {
    Stream* s = Lookup(id);
    if (!s) return false;
    return s->state != STREAM_FREE;
}
StreamState GetState(StreamID id) {
    Stream* s = Lookup(id);
    if (!s) return STREAM_FREE;
    return s->state;
}
StreamStats GetStats(StreamID id) {
    Stream* s = Lookup(id);
    if (!s) return {};
    return s->stats;
}

int SnapshotApps(AppInfo* out, int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
    for (int a = 0; a < MAX_APPS && n < max; a++) {
        AppSlot* as = &g_apps[a];
        if (!as->used) continue;
        int streams = 0;
        bool playing = false;
        uint32_t peak = 0;
        if (g_streams) {
            for (int i = 0; i < MAX_STREAMS; i++) {
                Stream* s = &g_streams[i];
                if (s->state == STREAM_FREE) continue;
                if (!StrEq(s->app, as->name)) continue;
                streams++;
                if (s->state == STREAM_PLAYING || s->state == STREAM_DRAINING) playing = true;
                if (s->stats.peak_level > peak) peak = s->stats.peak_level;
            }
        }
        if (streams == 0) continue;
        AppInfo* o = &out[n++];
        int i = 0;
        while (i < (int)sizeof(o->name) - 1 && as->name[i]) { o->name[i] = as->name[i]; i++; }
        o->name[i] = '\0';
        o->volume_pct = as->volume_pct;
        o->muted      = as->muted;
        o->peak       = peak;
        o->streams    = streams;
        o->playing    = playing;
    }
    return n;
}

void SetAppVolume(const char* app, int v) {
    AppSlot* s = FindAppOrCreate(app);
    if (!s) return;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s->volume_pct = v;
}
void SetAppMute(const char* app, bool mute) {
    AppSlot* s = FindAppOrCreate(app);
    if (!s) return;
    s->muted = mute;
}
int GetAppVolume(const char* app) {
    AppSlot* s = FindAppSlot(app);
    return s ? s->volume_pct : 100;
}
bool GetAppMute(const char* app) {
    AppSlot* s = FindAppSlot(app);
    return s ? s->muted : false;
}
void SetAppMixEnabled(bool on) { g_appmix_enabled = on; }
bool AppMixEnabled() { return g_appmix_enabled; }

void SetMasterVolume(int v) { if (v<0)v=0; if(v>100)v=100; g_master_volume = v; }
int  GetMasterVolume()      { return g_master_volume; }
void SetMasterMute(bool m)  { g_master_mute = m; }
bool GetMasterMute()        { return g_master_mute; }

void SetEqGains(int32_t b, int32_t m, int32_t t) {
    if (b < 256) b = 256; if (b > 16384) b = 16384;
    if (m < 256) m = 256; if (m > 16384) m = 16384;
    if (t < 256) t = 256; if (t > 16384) t = 16384;
    g_eq_bass = b; g_eq_mid = m; g_eq_treble = t;
}
void GetEqGains(int32_t* b, int32_t* m, int32_t* t) {
    if (b) *b = g_eq_bass;
    if (m) *m = g_eq_mid;
    if (t) *t = g_eq_treble;
}
void SetLimiterEnabled(bool on) { g_limiter_on = on; }
bool IsLimiterEnabled()         { return g_limiter_on; }

int  ActiveStreamCount() {
    int n = 0;
    if (!g_streams) return 0;
    for (int i = 0; i < MAX_STREAMS; i++) if (g_streams[i].state != STREAM_FREE) n++;
    return n;
}
bool Audible() {
    if (!g_streams) return false;
    for (int i = 0; i < MAX_STREAMS; i++) {
        const Stream& s = g_streams[i];
        // about -66 dB; the peak decays, so an open but silent stream falls below it
        if ((s.state == STREAM_PLAYING || s.state == STREAM_DRAINING) &&
            s.stats.peak_level > (uint32_t)AudioFormat::kMixMax / 2000u) return true;
    }
    return false;
}
const char* StreamName(StreamID id) {
    Stream* s = Lookup(id);
    if (!s) return "";
    return s->name;
}

// mix one period: pull from every live stream (per-stream + per-app gain/mute),
// sum, then master gain + optional EQ/limiter into `output`. Each stream's
// peak_level is set to a decaying peak of that stream's own contribution
// scaled by master, so the mixer rows show per-app meters. (mixer)
static void MixOnePeriod(int16_t* output, const uint32_t n_frames = PERIOD_FRAMES) {
    static int64_t accum[PERIOD_FRAMES * INTERNAL_CHANNELS];
    for (uint32_t i = 0; i < n_frames * INTERNAL_CHANNELS; i++) accum[i] = 0;
    if (!g_streams) {
        for (uint32_t i = 0; i < n_frames * INTERNAL_CHANNELS; i++) output[i] = 0;
        return;
    }

    // a squared curve: loudness is heard by ratio, so the lower half of the level is not
    // squeezed into a few steps. 80 gives -3.9 dB.
    int32_t master_q15 = g_master_mute ? 0
                       : g_mix_curve ? (int32_t)((g_master_volume * g_master_volume * 32768L) / 10000)
                                     : (int32_t)((g_master_volume * 32768L) / 100);
    static int32_t s_master_prev = -1;
    const int32_t master_from = (g_mix_ramps && s_master_prev >= 0) ? s_master_prev : master_q15;
    s_master_prev = master_q15;
    const bool eq_active = (g_eq_bass != 4096 || g_eq_mid != 4096 || g_eq_treble != 4096);

    for (int i = 0; i < MAX_STREAMS; i++) {
        Stream* s = &g_streams[i];
        if (s->state == STREAM_FREE) continue;
        // a pause fades out over one period before the stream stands still
        const bool pausing = g_mix_ramps && s->state == STREAM_PAUSED && (s->cur_lg_q15 || s->cur_rg_q15);
        if (s->state == STREAM_PAUSED && !pausing) {
            // keep the row, but let its meter fall to 0 while paused (mixer)
            s->cur_lg_q15 = s->cur_rg_q15 = g_mix_ramps ? 0 : s->cur_lg_q15;
            uint32_t pp = s->stats.peak_level;
            s->stats.peak_level = pp - (pp >> 5);
            continue;
        }
        if (s->prebuffering && s->state == STREAM_PLAYING) {
            // start once enough is queued, or when the writer stopped short of it
            if (s->count >= s->prebuf || (s->count && (uint32_t)(Timer::GetRealMs() - s->last_write_ms) > 200u))
                s->prebuffering = false;
            else continue;
        }

        // Per-app gain/mute folded into this stream's target, so both the
        // app and the stream level reuse the per-period glide (no clicks).
        int32_t app_q15 = 32768;
        if (g_appmix_enabled) {
            AppSlot* ap = FindAppSlot(s->app);
            if (ap) app_q15 = ap->muted ? 0 : (int32_t)((ap->volume_pct * 32768L) / 100);
        }
        int32_t stream_q15 = s->muted ? 0
                                       : (int32_t)((s->volume_pct * 32768L) / 100);
        stream_q15 = (int32_t)(((int64_t)stream_q15 * app_q15) >> 15);
        int32_t pan_l_q15 = 32768, pan_r_q15 = 32768;
        if (s->pan < 0) pan_r_q15 = 32768 + (s->pan * 32768 / 100);
        if (s->pan > 0) pan_l_q15 = 32768 - (s->pan * 32768 / 100);
        int32_t tgt_lg = (int32_t)(((int64_t)stream_q15 * pan_l_q15) >> 15);
        int32_t tgt_rg = (int32_t)(((int64_t)stream_q15 * pan_r_q15) >> 15);

        // Per-period exponential glide (≈ 4 ms tau @ 48 kHz, period 1024).
        // Cuts pop/click on volume changes and on stream open/close.
        if (pausing) tgt_lg = tgt_rg = 0;
        const int32_t from_lg = s->cur_lg_q15, from_rg = s->cur_rg_q15;
        if (g_mix_ramps) {
            // ramped sample by sample across the period: a step at the edge clicks
            s->cur_lg_q15 = tgt_lg;
            s->cur_rg_q15 = tgt_rg;
        } else {
            s->cur_lg_q15 += (tgt_lg - s->cur_lg_q15) >> 3;
            s->cur_rg_q15 += (tgt_rg - s->cur_rg_q15) >> 3;
        }
        int32_t lg_q15 = s->cur_lg_q15;
        int32_t rg_q15 = s->cur_rg_q15;

        uint32_t avail = s->count < n_frames ? s->count : n_frames;
        if (avail < n_frames && s->state == STREAM_PLAYING) {
            s->stats.underruns++;
            s->starved = true;
            if (s->lowlat) g_lowlat_dry++;
        }

        const bool is_fading = (s->state == STREAM_FADING && s->fade_total > 0);
        const int32_t fade_total = s->fade_total;
        const int32_t fade_rem   = s->fade_remaining;

        // Bulk copy with contiguous segments to avoid per-frame modulo
        // in the hot loop.
        uint32_t consumed = 0;
        uint32_t speak = 0;   // this stream's peak this period (mixer)
        while (consumed < avail) {
            uint32_t first_run = STREAM_RING_FRAMES - s->rd;
            uint32_t run = avail - consumed;
            if (run > first_run) run = first_run;

            for (uint32_t k = 0; k < run; k++) {
                uint32_t f = consumed + k;
                const MixSample* sp = &s->ring[(s->rd + k) * INTERNAL_CHANNELS];
                MixSample l = sp[0];
                MixSample r = sp[1];
                if (is_fading) {
                    int32_t fade_pos = fade_rem - (int32_t)f;
                    if (fade_pos < 0) fade_pos = 0;
                    int32_t g = (int32_t)(((int64_t)fade_pos << 15) / fade_total);
                    if (g > 32768) g = 32768;
                    l = (MixSample)(((int64_t)l * g) >> 15);
                    r = (MixSample)(((int64_t)r * g) >> 15);
                }
                if (g_mix_ramps) {
                    lg_q15 = from_lg + (int32_t)(((int64_t)(s->cur_lg_q15 - from_lg) * (f + 1)) / (int32_t)n_frames);
                    rg_q15 = from_rg + (int32_t)(((int64_t)(s->cur_rg_q15 - from_rg) * (f + 1)) / (int32_t)n_frames);
                    // running dry mid period: the last 64 frames fade instead of cutting
                    if (avail < n_frames && s->state == STREAM_PLAYING && avail - f <= 64) {
                        int32_t k64 = (int32_t)(avail - f - 1);
                        l = (MixSample)(((int64_t)l * k64) >> 6);
                        r = (MixSample)(((int64_t)r * k64) >> 6);
                    }
                }
                int64_t cl = ((int64_t)l * lg_q15) >> 15;
                int64_t cr = ((int64_t)r * rg_q15) >> 15;
                accum[f * INTERNAL_CHANNELS + 0] += cl;
                accum[f * INTERNAL_CHANNELS + 1] += cr;
                uint64_t ml = (uint64_t)(cl < 0 ? -cl : cl);
                uint64_t mr = (uint64_t)(cr < 0 ? -cr : cr);
                uint32_t m = (uint32_t)(ml > mr ? ml : mr);
                if (m > speak) speak = m;
            }
            s->rd = (s->rd + run) % STREAM_RING_FRAMES;
            s->count -= run;
            s->stats.frames_consumed += run;
            consumed += run;
        }

        // decaying per-stream peak (holds long enough for a ~30 Hz UI poll).
        // only advance it when this period actually mixed samples: an idle or
        // underrunning ring must not erase the last level (the pcspk fallback
        // pumps many empty periods). (mixer)
        if (avail > 0) {
            uint32_t pv = (uint32_t)(((int64_t)speak * master_q15) >> 15);
            uint32_t prev = s->stats.peak_level;
            uint32_t decayed = prev - (prev >> 5);
            s->stats.peak_level = pv > decayed ? pv : decayed;
        }

        // the fade lasts a span of time, not a count of played frames. A period counts as elapsed even
        // when the ring had no samples for it, so an underrun cannot keep a closing stream in FADING.
        if (s->state == STREAM_FADING) {
            s->fade_remaining -= (int32_t)n_frames;
            if (s->fade_remaining <= 0 || s->count == 0) FreeSlot(s);
        }

        if (s->state == STREAM_DRAINING && s->count == 0) FreeSlot(s);
        // ran dry: come back with a ramp, and prebuffer again as pulseaudio does
        if (s->state == STREAM_PLAYING && avail < n_frames && g_mix_ramps) s->cur_lg_q15 = s->cur_rg_q15 = 0;
        if (s->state == STREAM_PLAYING && s->count == 0 && s->prebuf) s->prebuffering = true;
    }

    // Master gain + optional EQ + optional limiter + s16 encode.
    // Hot loop is constant-stride to give the auto-vectoriser a chance.
    if (!eq_active && !g_limiter_on) {
        const uint32_t total = n_frames * INTERNAL_CHANNELS;
        for (uint32_t i = 0; i < total; i++) {
            const int32_t m = master_from + (int32_t)(((int64_t)(master_q15 - master_from) * (int32_t)(i / INTERNAL_CHANNELS + 1)) / (int32_t)n_frames);
            int64_t v = (accum[i] * m) >> 15;
            if (v > AudioFormat::kMixMax) v = AudioFormat::kMixMax;
            else if (v < AudioFormat::kMixMin) v = AudioFormat::kMixMin;
            output[i] = AudioFormat::ClampToS16((MixSample)v);
        }
    } else {
        for (uint32_t f = 0; f < n_frames; f++) {
            const int32_t m = master_from + (int32_t)(((int64_t)(master_q15 - master_from) * (int32_t)(f + 1)) / (int32_t)n_frames);
            for (int c = 0; c < INTERNAL_CHANNELS; c++) {
                int64_t v = (accum[f * INTERNAL_CHANNELS + c] * m) >> 15;
                if (v > AudioFormat::kMixMax) v = AudioFormat::kMixMax;
                else if (v < AudioFormat::kMixMin) v = AudioFormat::kMixMin;
                MixSample sm = (MixSample)v;
                if (eq_active)  sm = EqProcess(c, sm);
                if (g_limiter_on) sm = LimiterProcess(sm);
                output[f * INTERNAL_CHANNELS + c] = AudioFormat::ClampToS16(sm);
            }
        }
    }
}

void RenderPeriodForTest(int16_t* out) {
    if (out) MixOnePeriod(out);
}

uint32_t Tick(uint32_t frames) {
    if (!g_initialised || !g_streams) return 0;
    AudioBackend* be = AudioServer::ActiveBackend();
    if (!be || !be->IsReady()) return 0;

    // be->Tick() (hardware queue refresh and codec housekeeping) is done once per pump by
    // AudioServer::Tick(), which also decides how much to mix.
    if (frames == 0 || frames > PERIOD_FRAMES) frames = PERIOD_FRAMES;
    static int16_t output[PERIOD_FRAMES * INTERNAL_CHANNELS];
    MixOnePeriod(output, frames);

    uint32_t done = be->Submit(output, frames);
    ReleaseStreamsIfIdle();
    return done;
}

void Dump() {
    if (!g_streams) {
        SerialLogger::Log("[AudioMixer] active=0 master=");
        SerialLogger::LogDec(g_master_volume);
        SerialLogger::Log(g_master_mute ? " (muted)" : "");
        SerialLogger::Log("\r\n");
        return;
    }
    SerialLogger::Log("[AudioMixer] active=");
    SerialLogger::LogDec(ActiveStreamCount());
    SerialLogger::Log(" master=");
    SerialLogger::LogDec(g_master_volume);
    SerialLogger::Log(g_master_mute ? " (muted)" : "");
    SerialLogger::Log("\r\n");
    for (int i = 0; i < MAX_STREAMS; i++) {
        Stream* s = &g_streams[i];
        if (s->state == STREAM_FREE) continue;
        SerialLogger::Log("  [");
        SerialLogger::LogDec(i);
        SerialLogger::Log("] ");
        SerialLogger::Log(s->name);
        SerialLogger::Log(" app=");
        SerialLogger::Log(s->app);
        SerialLogger::Log(" pid=");
        SerialLogger::LogDec((int)s->owner_pid);
        {
            char st[2] = { StateChar(s->state), 0 };
            SerialLogger::Log(" st=");
            SerialLogger::Log(st);
        }
        SerialLogger::Log("  vol=");
        SerialLogger::LogDec(s->volume_pct);
        SerialLogger::Log(" rate=");
        SerialLogger::LogDec((int)s->src_rate);
        SerialLogger::Log(" ch=");
        SerialLogger::LogDec(s->src_channels);
        SerialLogger::Log(" buf=");
        SerialLogger::LogDec((int)s->count);
        SerialLogger::Log("\r\n");
    }
}

} // namespace AudioMixer
