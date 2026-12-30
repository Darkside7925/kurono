#include "pulse_server.h"
#include "../kernel/heap.h"
#include "../net/unix_socket.h"
#include "serial.h"
#include "timer.h"
#include "../fs/kvfs.h"
#include "audio_mixer.h"
#include "audio_format.h"
#include "audio_server.h"
#include "audio_backend.h"
#include "../proc/spinlock.h"
#include "audio_r3.h"
#include "../linux/mic_privacy.h"
#include "../linux/privacy.h"
#include "../linux/linux_syscall.h"

// a pulseaudio native-protocol server matched to the upstream command numbers and
// structures, protocol version 12. libpulse also needs PA_COMMAND_REQUEST, or it fills
// its buffer once and waits forever.

namespace {

struct Stream {
    bool     in_use;
    uint32_t channel;
    uint32_t sample_rate;    // client-side rate
    uint8_t  channels;
    uint8_t  format;         // pa sample format code
    int      mixer_id;       // AudioMixer::StreamID, -1 if not bound
    uint32_t frame_bytes;    // client-side bytes per frame
    bool     low;            // the program asked for a short buffer: a call or a game
    uint8_t  trims, trim_age;   // cuts in a row that it filled up again; checks since the last one
    uint32_t trim_from;      // how deep the queue was before the last cut
    uint32_t tlength;        // negotiated target buffer bytes
    uint32_t minreq;         // negotiated minimum request bytes
    // pacing: total client bytes we have asked for so far vs the mixer's
    // consumed-frame counter converted back into client bytes.
    uint64_t requested_bytes;
    uint64_t written_bytes;  // client bytes received on the data channel
    // record streams: capture source and fragment pacing.
    bool     record;
    uint32_t fragsize;
    int      capture_id;
    uint64_t sent_bytes;
    uint64_t next_send_ms;
    uint64_t next_send_us;   // record streams: the same, not rounded
    uint64_t overflow_count;
    bool     overflow_notified;
    Privacy::Who who;        // the program that asked for this recording
    uint32_t offs;           // the microphone switch's off count when it started
    uint32_t owner_client;   // for the stream list
    bool     drain_pending;  // a DRAIN waiting for the last sample to play
    uint32_t drain_tag;
    uint64_t drain_due_ms;
    uint32_t cap_acc;
    int16_t  cap_l, cap_r;
    // playback gaps: the mixer found the stream dry while it was being fed
    uint32_t seen_underruns;
    uint32_t last_write_ms;
    uint32_t last_gap_log_ms;
    // what the [pulserate] line of the last 10 s is made from
    uint64_t rate_t0, rate_bytes, rate_written;
    uint32_t rate_dry;
    uint32_t level_min, level_max;
    uint64_t creep_t0;       // the least that was queued since then
    uint32_t creep_min;
};

struct TxPkt { uint16_t len; uint8_t data[1044]; };
struct Client {
    bool   in_use;
    int    sd;
    bool   authed;
    uint32_t version;     // negotiated protocol version for this client
    uint32_t client_index;
    uint32_t gen;        // unique per client record, checked with id
    bool     busy;       // on_data is reading its packets: not reaped now
    Privacy::Who conn;   // the program that connected
    char   app[32];      // SET_CLIENT_NAME: the app name for the mixer rows (mixer)
    Stream streams[PulseServer::PA_MAX_STREAMS_PER_CLIENT];
    uint8_t rx[65536];   // a stream data packet can be the client tlength
    int    rx_len;
    bool   tx_failed;
    TxPkt  txq[4];
    int    tx_head, tx_tail, tx_count;
    Client* next_dead;
};

// a recording that was asked for, waiting for the person's answer or not
struct RecordAsk {
    bool     active;
    uint32_t question;
    uint32_t client_id, client_gen;
    uint32_t tag;
    uint8_t  fmt, ch;
    uint32_t rate, maxlength, fragsize;
    Privacy::Who who;
};
static RecordAsk g_ask = {};      // the one behind the open question
// the client table and every stream in it. taken for a whole packet, a connect or a pacing
// visit; inside it come the reap lock, the pump lock and the socket locks.
static Spinlock g_srv_lock;
static Spinlock g_reap_lock;
static Client* g_dead;            // dropped clients; memory and sockets go back once the lock is free
struct ReapGuard {
    ReapGuard() { g_reap_lock.Lock(); }
    ~ReapGuard();
};

// ~32 kb per client; allocated when a client connects and freed when it goes,
// so an idle audio server keeps only the 16 pointers.
Client* g_clients[PulseServer::PA_MAX_CLIENTS];
int    g_listen_sd = -1;
uint32_t g_next_client_idx = 100;
uint32_t g_next_client_gen = 1;
uint32_t g_next_channel    = 1;

// protocol 15: card info and the v13/v15 reply fields (client index, sink
// proplists/state, configured latency, latency counters, server channel map),
// needed by pavucontrol; the reply uses the lower of the client version and 15,
// and kurono.pulse.v15=0 caps it at the old 12.
constexpr uint32_t PA_VERSION = 15;
// pa sample format codes (upstream sample_spec.h).
constexpr uint8_t PA_SAMPLE_U8        = 0;
constexpr uint8_t PA_SAMPLE_S16LE     = 3;
constexpr uint8_t PA_SAMPLE_FLOAT32LE = 5;
constexpr uint8_t PA_SAMPLE_S32LE     = 7;

inline uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
inline void put_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
inline void put_be64(uint8_t* p, uint64_t v) {
    put_be32(p, (uint32_t)(v >> 32));
    put_be32(p + 4, (uint32_t)v);
}

// PA tag bytes (subset).
enum {
    PA_TAG_STRING = 't', PA_TAG_STRING_NULL = 'N',
    PA_TAG_U32 = 'L', PA_TAG_U8 = 'B', PA_TAG_U64 = 'R',
    PA_TAG_S64 = 'r', PA_TAG_SAMPLE_SPEC = 'a',
    PA_TAG_ARBITRARY = 'x', PA_TAG_BOOLEAN_TRUE = '1',
    PA_TAG_BOOLEAN_FALSE = '0', PA_TAG_TIMEVAL = 'T',
    PA_TAG_USEC = 'U', PA_TAG_CHANNEL_MAP = 'm',
    PA_TAG_CVOLUME = 'v', PA_TAG_PROPLIST = 'P',
    PA_TAG_VOLUME = 'V', PA_TAG_FORMAT_INFO = 'f',
};

// PA command codes - the REAL upstream numbering.
enum {
    PA_COMMAND_ERROR                    = 0,
    PA_COMMAND_TIMEOUT                  = 1,
    PA_COMMAND_REPLY                    = 2,
    PA_COMMAND_CREATE_PLAYBACK_STREAM   = 3,
    PA_COMMAND_DELETE_PLAYBACK_STREAM   = 4,
    PA_COMMAND_CREATE_RECORD_STREAM     = 5,
    PA_COMMAND_DELETE_RECORD_STREAM     = 6,
    PA_COMMAND_EXIT                     = 7,
    PA_COMMAND_AUTH                     = 8,
    PA_COMMAND_SET_CLIENT_NAME          = 9,
    PA_COMMAND_DRAIN_PLAYBACK_STREAM    = 12,
    PA_COMMAND_STAT                     = 13,
    PA_COMMAND_GET_PLAYBACK_LATENCY     = 14,
    PA_COMMAND_GET_SERVER_INFO          = 20,
    PA_COMMAND_GET_SINK_INFO            = 21,
    PA_COMMAND_GET_SINK_INFO_LIST       = 22,
    PA_COMMAND_GET_SOURCE_INFO          = 23,
    PA_COMMAND_GET_SOURCE_INFO_LIST     = 24,
    PA_COMMAND_GET_CLIENT_INFO          = 27,
    PA_COMMAND_GET_CLIENT_INFO_LIST     = 28,
    PA_COMMAND_GET_SINK_INPUT_INFO      = 29,
    PA_COMMAND_GET_SINK_INPUT_INFO_LIST = 30,
    PA_COMMAND_GET_SOURCE_OUTPUT_INFO   = 31,
    PA_COMMAND_GET_SOURCE_OUTPUT_INFO_LIST = 32,
    PA_COMMAND_SUBSCRIBE                = 35,
    PA_COMMAND_CORK_PLAYBACK_STREAM     = 41,
    PA_COMMAND_FLUSH_PLAYBACK_STREAM    = 42,
    PA_COMMAND_TRIGGER_PLAYBACK_STREAM  = 43,
    PA_COMMAND_SET_PLAYBACK_STREAM_NAME = 46,
    PA_COMMAND_GET_RECORD_LATENCY       = 57,
    PA_COMMAND_CORK_RECORD_STREAM       = 58,
    PA_COMMAND_FLUSH_RECORD_STREAM      = 59,
    PA_COMMAND_REQUEST                  = 61,   // server -> client
    PA_COMMAND_OVERFLOW                 = 62,
    PA_COMMAND_GET_CARD_INFO            = 88,
    PA_COMMAND_GET_CARD_INFO_LIST       = 89,
};
constexpr uint32_t PA_ERR_ACCESS       = 1;
constexpr uint32_t PA_ERR_INVALID      = 3;
constexpr uint32_t PA_ERR_NOENTITY     = 5;
constexpr uint32_t PA_ERR_NORESOURCE   = 5;
constexpr uint32_t PA_ERR_NOTSUPPORTED = 19;
constexpr uint32_t PA_COMMAND_RECORD_STREAM_KILLED = 65;

Client* find_client(int sd) {
    for (int i = 0; i < PulseServer::PA_MAX_CLIENTS; i++) {
        Client* c = g_clients[i];
        if (c && c->in_use && c->sd == sd) return c;
    }
    return nullptr;
}

Client* find_client_by_id_locked(uint32_t id, uint32_t gen) {
    if (!id || !gen) return nullptr;
    for (int i = 0; i < PulseServer::PA_MAX_CLIENTS; i++) {
        Client* c = g_clients[i];
        if (c && c->in_use && c->client_index == id && c->gen == gen) return c;
    }
    return nullptr;
}

inline int put_u32(uint8_t* p, uint32_t v);
void send_packet(int sd, const uint8_t* payload, int payload_len);

void send_record_killed(int sd, uint32_t channel) {
    uint8_t buf[24];
    int p = 0;
    p += put_u32(buf + p, PA_COMMAND_RECORD_STREAM_KILLED);
    p += put_u32(buf + p, 0xFFFFFFFFu);
    p += put_u32(buf + p, channel);
    send_packet(sd, buf, p);
}

// fresh: a zeroed record, taken over when a place is free
Client* add_client(Client*& fresh, int sd, const Privacy::Who& who) {
    for (int i = 0; i < PulseServer::PA_MAX_CLIENTS; i++) {
        if (!g_clients[i]) { g_clients[i] = fresh; fresh = nullptr; }
        Client* c = g_clients[i];
        if (!c->in_use) {
            c->in_use = true;
            c->sd = sd;
            c->authed = false;
            c->version = 12;
            c->client_index = g_next_client_idx++;
            c->gen = g_next_client_gen++;
            if (!c->gen) c->gen = g_next_client_gen++;
            c->busy = false;
            c->conn = who;
            c->rx_len = 0;
            c->app[0] = 0;
            for (int j = 0; j < PulseServer::PA_MAX_STREAMS_PER_CLIENT; j++) {
                c->streams[j].in_use = false;
                c->streams[j].mixer_id = -1;
                c->streams[j].capture_id = -1;
                c->streams[j].record = false;
            }
            return c;
        }
    }
    return nullptr;
}

static AudioFormat::SampleFormat pa_to_fmt(uint8_t pa) {
    switch (pa) {
        case PA_SAMPLE_U8:        return AudioFormat::FMT_U8;
        case PA_SAMPLE_S16LE:     return AudioFormat::FMT_S16_LE;
        case PA_SAMPLE_FLOAT32LE: return AudioFormat::FMT_F32_LE;
        case PA_SAMPLE_S32LE:     return AudioFormat::FMT_S32_LE;
        default:                  return AudioFormat::FMT_S16_LE;
    }
}
static bool pa_fmt_supported(uint8_t pa) {
    return pa == PA_SAMPLE_U8 || pa == PA_SAMPLE_S16LE ||
           pa == PA_SAMPLE_FLOAT32LE || pa == PA_SAMPLE_S32LE;
}

// a client only ever names its own streams: another one's channel number is
// easy to guess.
static Stream* find_stream(Client* c, uint32_t channel) {
    if (!c) return nullptr;
    for (int j = 0; j < PulseServer::PA_MAX_STREAMS_PER_CLIENT; j++) {
        Stream* s = &c->streams[j];
        if (s->in_use && s->channel == channel) return s;
    }
    return nullptr;
}

static bool tx_enqueue(Client* c, const uint8_t* data, int len) {
    if (!c || c->tx_failed) return false;
    if (len <= 0 || len > (int)sizeof(c->txq[0].data)) return false;
    if (c->tx_count >= 4) { c->tx_failed = true; return false; }   // the next reap drops it
    TxPkt& q = c->txq[c->tx_tail];
    q.len = (uint16_t)len;
    for (int i = 0; i < len; i++) q.data[i] = data[i];
    c->tx_tail = (c->tx_tail + 1) % 4;
    c->tx_count++;
    return true;
}

static void tx_flush(Client* c) {
    if (!c || !c->in_use || c->tx_failed) return;
    while (c->tx_count > 0 && c->sd >= 0) {
        TxPkt& q = c->txq[c->tx_head];
        int w = UnixSocket::KernelInjectAll(c->sd, q.data, (int)q.len);
        if (w != (int)q.len) break;
        c->tx_head = (c->tx_head + 1) % 4;
        c->tx_count--;
    }
}

void send_packet(int sd, const uint8_t* payload, int payload_len) {
    if (payload_len < 0) payload_len = 0;
    if (payload_len > 1024) payload_len = 1024;
    uint8_t pkt[20 + 1024];
    put_be32(pkt + 0,  (uint32_t)payload_len);
    put_be32(pkt + 4,  0xFFFFFFFFu);
    put_be32(pkt + 8,  0);
    put_be32(pkt + 12, 0);
    put_be32(pkt + 16, 0);
    for (int i = 0; i < payload_len; i++) pkt[20 + i] = payload[i];
    Client* c = find_client(sd);
    if (!c) { UnixSocket::KernelInjectAll(sd, pkt, 20 + payload_len); return; }
    if (c->tx_failed) return;
    if (c->tx_count > 0 || UnixSocket::KernelInjectAll(sd, pkt, 20 + payload_len) != 20 + payload_len)
        tx_enqueue(c, pkt, 20 + payload_len);
}

// record data packet: a full client ring skips this sound block; the stream and
// client stay alive, the skip is counted and OVERFLOW is sent once.
void send_memblock_packet(int sd, uint32_t channel, uint64_t offset,
                          const uint8_t* payload, int payload_len) {
    if (payload_len < 0) payload_len = 0;
    if (payload_len > 8192) payload_len = 8192;
    static uint8_t pkt[20 + 8192];
    put_be32(pkt + 0,  (uint32_t)payload_len);
    put_be32(pkt + 4,  channel);
    put_be32(pkt + 8,  (uint32_t)(offset >> 32));
    put_be32(pkt + 12, (uint32_t)offset);
    put_be32(pkt + 16, 0);
    for (int i = 0; i < payload_len; i++) pkt[20 + i] = payload[i];
    Client* c = find_client(sd);
    if (!c || c->tx_failed) return;
    bool ok = c->tx_count == 0 && UnixSocket::KernelInjectAll(sd, pkt, 20 + payload_len) == 20 + payload_len;
    if (!ok) {
        Stream* st = find_stream(c, channel);
        if (st) {
            st->overflow_count++;
            if (!st->overflow_notified) {
                st->overflow_notified = true;
                uint8_t ob[24]; int op = 0;
                op += put_u32(ob + op, PA_COMMAND_OVERFLOW);
                op += put_u32(ob + op, 0xFFFFFFFFu);
                op += put_u32(ob + op, channel);
                send_packet(sd, ob, op);
            }
        }
    }
}

// tagstruct writers
inline int put_u32(uint8_t* p, uint32_t v) {
    p[0] = PA_TAG_U32;
    put_be32(p + 1, v);
    return 5;
}
inline int put_string(uint8_t* p, const char* s) {
    p[0] = PA_TAG_STRING;
    int n = 0; while (s[n]) n++;
    for (int i = 0; i < n; i++) p[1 + i] = (uint8_t)s[i];
    p[1 + n] = 0;
    return 2 + n;
}
inline int put_str_null(uint8_t* p) { p[0] = PA_TAG_STRING_NULL; return 1; }
inline int put_bool(uint8_t* p, bool v) { p[0] = v ? PA_TAG_BOOLEAN_TRUE : PA_TAG_BOOLEAN_FALSE; return 1; }
inline int put_sample_spec(uint8_t* p, uint8_t fmt, uint8_t ch, uint32_t rate) {
    p[0] = PA_TAG_SAMPLE_SPEC;
    p[1] = fmt; p[2] = ch;
    put_be32(p + 3, rate);
    return 7;
}
inline int put_channel_map_stereo(uint8_t* p) {
    p[0] = PA_TAG_CHANNEL_MAP;
    p[1] = 2;
    p[2] = 1;   // PA_CHANNEL_POSITION_FRONT_LEFT
    p[3] = 2;   // PA_CHANNEL_POSITION_FRONT_RIGHT
    return 4;
}
inline int put_channel_map_n(uint8_t* p, uint8_t n) {
    // echo back a plausible map for n channels: mono=center, else L,R,...
    p[0] = PA_TAG_CHANNEL_MAP;
    p[1] = n;
    if (n == 1) { p[2] = 0; return 3; }   // MONO
    for (uint8_t i = 0; i < n; i++) p[2 + i] = (uint8_t)(1 + i);
    return 2 + n;
}
inline int put_cvolume_norm(uint8_t* p, uint8_t n) {
    p[0] = PA_TAG_CVOLUME;
    p[1] = n;
    for (uint8_t i = 0; i < n; i++) put_be32(p + 2 + i * 4, 0x10000u);  // PA_VOLUME_NORM
    return 2 + n * 4;
}
inline int put_usec(uint8_t* p, uint64_t usec) {
    p[0] = PA_TAG_USEC;
    put_be64(p + 1, usec);
    return 9;
}
inline int put_s64(uint8_t* p, int64_t v) {
    p[0] = PA_TAG_S64;
    put_be64(p + 1, (uint64_t)v);
    return 9;
}
inline int put_timeval(uint8_t* p, uint32_t sec, uint32_t usec) {
    p[0] = PA_TAG_TIMEVAL;
    put_be32(p + 1, sec);
    put_be32(p + 5, usec);
    return 9;
}
inline int put_proplist_empty(uint8_t* p) {
    p[0] = PA_TAG_PROPLIST;
    p[1] = PA_TAG_STRING_NULL;   // proplist is a string list ending in NULL
    return 2;
}
inline int put_volume(uint8_t* p, uint32_t v) {
    p[0] = PA_TAG_VOLUME;
    put_be32(p + 1, v);
    return 5;
}
inline int put_u64(uint8_t* p, uint64_t v) {
    p[0] = PA_TAG_U64;
    put_be64(p + 1, v);
    return 9;
}

// tagstruct reader
struct TagReader {
    const uint8_t* p;
    int len;
    int pos;
    bool ok;
};
static bool rd_u32(TagReader& r, uint32_t* out) {
    if (!r.ok || r.pos + 5 > r.len || r.p[r.pos] != PA_TAG_U32) { r.ok = false; return false; }
    *out = be32(r.p + r.pos + 1);
    r.pos += 5;
    return true;
}
static bool rd_bool(TagReader& r, bool* out) {
    if (!r.ok || r.pos + 1 > r.len) { r.ok = false; return false; }
    uint8_t t = r.p[r.pos];
    if (t != PA_TAG_BOOLEAN_TRUE && t != PA_TAG_BOOLEAN_FALSE) { r.ok = false; return false; }
    *out = (t == PA_TAG_BOOLEAN_TRUE);
    r.pos += 1;
    return true;
}
static bool rd_string_skip(TagReader& r) {
    if (!r.ok || r.pos >= r.len) { r.ok = false; return false; }
    if (r.p[r.pos] == PA_TAG_STRING_NULL) { r.pos += 1; return true; }
    if (r.p[r.pos] != PA_TAG_STRING) { r.ok = false; return false; }
    int q = r.pos + 1;
    while (q < r.len && r.p[q]) q++;
    if (q >= r.len) { r.ok = false; return false; }
    r.pos = q + 1;
    return true;
}
// copy a tagstruct string into out (nul-terminated, truncated); false if the
// next tag is not a string. (mixer)
static bool rd_string_copy(TagReader& r, char* out, int cap) {
    if (out && cap > 0) out[0] = 0;
    if (!r.ok || r.pos >= r.len) { r.ok = false; return false; }
    if (r.p[r.pos] == PA_TAG_STRING_NULL) { r.pos += 1; return true; }
    if (r.p[r.pos] != PA_TAG_STRING) { r.ok = false; return false; }
    int q = r.pos + 1;
    int o = 0;
    while (q < r.len && r.p[q]) {
        if (out && o < cap - 1) out[o++] = (char)r.p[q];
        q++;
    }
    if (q >= r.len) { r.ok = false; return false; }
    if (out && cap > 0) out[o] = 0;
    r.pos = q + 1;
    return true;
}
// v13+ SET_CLIENT_NAME sends a proplist; pull application.name out of it.
static bool rd_proplist_app(TagReader& r, char* out, int cap) {
    if (out && cap > 0) out[0] = 0;
    if (!r.ok || r.pos >= r.len || r.p[r.pos] != PA_TAG_PROPLIST) return false;
    r.pos++;
    while (r.pos < r.len) {
        if (r.p[r.pos] == PA_TAG_STRING_NULL) { r.pos++; return true; }
        char key[40];
        if (!rd_string_copy(r, key, (int)sizeof(key))) return false;
        uint32_t len = 0;
        if (!rd_u32(r, &len)) return false;
        if (r.pos + 5 > r.len || r.p[r.pos] != PA_TAG_ARBITRARY) { r.ok = false; return false; }
        uint32_t rawlen = be32(r.p + r.pos + 1);
        r.pos += 5;
        // the length is the client's own number: compare unsigned, a huge one went negative
        if (rawlen != len || len > (uint32_t)(r.len - r.pos)) { r.ok = false; return false; }
        if (out && cap > 0 && key[0] == 'a') {
            const char* want = "application.name";
            int i = 0; while (want[i] && key[i] == want[i]) i++;
            if (!want[i] && !key[i]) {
                int n = (int)len; if (n > cap - 1) n = cap - 1;
                for (int k = 0; k < n; k++) out[k] = (char)r.p[r.pos + k];
                out[n] = 0;
            }
        }
        r.pos += (int)len;
    }
    r.ok = false;
    return false;
}
static bool rd_sample_spec(TagReader& r, uint8_t* fmt, uint8_t* ch, uint32_t* rate) {
    if (!r.ok || r.pos + 7 > r.len || r.p[r.pos] != PA_TAG_SAMPLE_SPEC) { r.ok = false; return false; }
    *fmt  = r.p[r.pos + 1];
    *ch   = r.p[r.pos + 2];
    *rate = be32(r.p + r.pos + 3);
    r.pos += 7;
    return true;
}
static bool rd_channel_map_skip(TagReader& r) {
    if (!r.ok || r.pos + 2 > r.len || r.p[r.pos] != PA_TAG_CHANNEL_MAP) { r.ok = false; return false; }
    int n = r.p[r.pos + 1];
    if (r.pos + 2 + n > r.len) { r.ok = false; return false; }
    r.pos += 2 + n;
    return true;
}
static bool rd_cvolume_skip(TagReader& r) {
    if (!r.ok || r.pos + 2 > r.len || r.p[r.pos] != PA_TAG_CVOLUME) { r.ok = false; return false; }
    int n = r.p[r.pos + 1];
    if (r.pos + 2 + n * 4 > r.len) { r.ok = false; return false; }
    r.pos += 2 + n * 4;
    return true;
}
static bool rd_timeval(TagReader& r, uint32_t* sec, uint32_t* usec) {
    if (!r.ok || r.pos + 9 > r.len || r.p[r.pos] != PA_TAG_TIMEVAL) { r.ok = false; return false; }
    *sec  = be32(r.p + r.pos + 1);
    *usec = be32(r.p + r.pos + 5);
    r.pos += 9;
    return true;
}

// Reply header for any successful command: [u32 PA_COMMAND_REPLY, u32 tag]
int reply_header(uint8_t* buf, uint32_t tag) {
    int p = 0;
    p += put_u32(buf + p, PA_COMMAND_REPLY);
    p += put_u32(buf + p, tag);
    return p;
}

void send_error(int sd, uint32_t tag, uint32_t code) {
    uint8_t buf[32];
    int p = 0;
    p += put_u32(buf + p, PA_COMMAND_ERROR);
    p += put_u32(buf + p, tag);
    p += put_u32(buf + p, code);
    send_packet(sd, buf, p);
}

// server-initiated REQUEST: ask the client for `bytes` more of stream data.
// tag is the server-message sentinel 0xFFFFFFFF, exactly like upstream.
static void send_drain_reply(int sd, uint32_t tag) {
    uint8_t b[16];
    int n = reply_header(b, tag);
    send_packet(sd, b, n);
}

void send_request(int sd, uint32_t channel, uint32_t bytes) {
    uint8_t buf[24];
    int p = 0;
    p += put_u32(buf + p, PA_COMMAND_REQUEST);
    p += put_u32(buf + p, 0xFFFFFFFFu);
    p += put_u32(buf + p, channel);
    p += put_u32(buf + p, bytes);
    send_packet(sd, buf, p);
}

// one sink/source record for the negotiated protocol version.
int fill_sink_record(uint8_t* buf, bool is_source, uint32_t version) {
    int p = 0;
    uint64_t latency_us = 0;
    {
        AudioBackend* be = AudioServer::ActiveBackend();
        if (be) {
            __uint128_t q = (__uint128_t)be->QueuedFrames() * 1000000ull / 48000ull;
            latency_us = q > ~(uint64_t)0 ? ~(uint64_t)0 : (uint64_t)q;
        }
    }
    p += put_u32(buf + p, 0);                                       // index
    p += put_string(buf + p, is_source ? "alsa_input.kurono"
                                       : "alsa_output.kurono");     // name
    p += put_string(buf + p, is_source ? "Kurono Built-in Mic"
                                       : "Kurono Built-in Audio");  // description
    p += put_sample_spec(buf + p, PA_SAMPLE_S16LE, 2, 48000);
    p += put_channel_map_stereo(buf + p);
    p += put_u32(buf + p, 0xFFFFFFFFu);                             // owner_module
    p += put_cvolume_norm(buf + p, 2);
    p += put_bool(buf + p, false);                                  // muted
    p += put_u32(buf + p, 0xFFFFFFFFu);                             // monitor idx
    p += put_str_null(buf + p);                                     // monitor name
    p += put_usec(buf + p, latency_us);                             // latency
    p += put_string(buf + p, "kurono");                             // driver
    p += put_u32(buf + p, 0);                                       // flags
    if (version >= 13) {
        p += put_proplist_empty(buf + p);                           // proplist
        p += put_usec(buf + p, 0);                                  // requested latency
    }
    if (version >= 15) {
        p += put_volume(buf + p, 0x10000u);                         // base volume
        p += put_u32(buf + p, 0);                                   // state running
        p += put_u32(buf + p, 256);                                 // volume steps
        p += put_u32(buf + p, 0xFFFFFFFFu);                         // card index
    }
    return p;
}

void reap_dead_clients();

}   // namespace
bool g_pulse_v15 = true;      // kurono.pulse.v15=0: old v12 replies
bool g_pulse_trace = false;   // kurono.pulse.trace=1: one line per client command
bool g_pulse_drain = true;    // kurono.pulse.drain=0: DRAIN answered at once, FLUSH ignored
bool g_pulse_rec_exact = true;   // kurono.pulse.recpace=0: whole ms per fragment, loses samples.
// a call's playback is driven by its microphone: cubeb answers every record fragment with
// the same number of played frames and does not look at our REQUESTs. one fragment per
// visit gave a stream of 12.5 ms fragments less than real time as soon as the visits came
// later than that. now every fragment the microphone has filled goes out in the visit, on
// the microphone's own clock. kurono.pulse.recdue=0: one fragment per visit, by the timer.
bool g_pulse_rec_due = true;
bool g_pulse_wrfree = true;        // kurono.pulse.wrfree=0: every write to the server takes the linux layer's lock
bool g_pulse_trim_asked = true;    // kurono.pulse.trim=all: also streams that named no buffer size, again and again (old)
bool g_pulse_trim = true;          // kurono.pulse.trim=0: what piled up in a call stays queued
// the client works the sound's place out itself: read index minus the sink's latency. the
// sink's latency is the card's queue alone; with the stream's own queue counted in as well
// (up to 350 ms) the reported place was that much too early, and a film's picture ran that
// much behind its sound. kurono.pulse.lat=ring: as before.
bool g_pulse_lat_card = true;
bool g_pulse_prebuf_full = true;   // kurono.pulse.prebuf=half: start at half the buffer, as before
bool g_pulse_prebuf = true;   // kurono.pulse.prebuf=0: play from the first write
// at least this much is kept queued for a playback stream that asked for 150 ms
// or more (media players, firefox asks 200 ms): the pacing waits for the big
// kernel lock for up to 240 ms (seen on the laptop) and such a buffer ran dry in
// that time. streams that ask for less (calls, games) keep their own size.
// kurono.pulse.mintl=0 keeps what every client asked for.
uint32_t g_pulse_min_tlength_ms = 350;
static uint32_t g_pace_prev_ms, g_pace_late_ms;
bool g_pulse_pace_ring = true;   // kurono.pulsepace=0: consumed = mixer frames consumed, rescaled
namespace {
// how many bytes the sink has played. count what was written minus what is still
// queued, as pulseaudio does, because the old estimate drifted and eventually stopped pacing.
uint64_t consumed_client_bytes(const Stream* s, const AudioMixer::StreamStats& st) {
    if (!g_pulse_pace_ring) {
        __uint128_t v = (__uint128_t)st.frames_consumed * s->sample_rate * s->frame_bytes / 48000ull;
        return v > ~(uint64_t)0 ? ~(uint64_t)0 : (uint64_t)v;
    }
    uint64_t ring = st.frames_written > st.frames_consumed ? st.frames_written - st.frames_consumed : 0;
    __uint128_t q = (__uint128_t)ring * s->sample_rate * s->frame_bytes / 48000ull;
    uint64_t queued = q > ~(uint64_t)0 ? ~(uint64_t)0 : (uint64_t)q;
    return s->written_bytes > queued ? s->written_bytes - queued : 0;
}
void reap_dead_clients_locked();
void drop_client_locked(Client* c, const char* why);

static const uint32_t PA_ATTR_MAX = 16u << 20;   // largest buffer a client may ask for

static void open_record(Client* c, const RecordAsk& a) {
    const uint32_t tag = a.tag, rate = a.rate;
    const uint8_t fmt = a.fmt, ch = a.ch;
    uint32_t maxlength = a.maxlength, fragsize = a.fragsize;
    // the off count first: a switch-off after this line ends the stream in Pace()
    const uint32_t offs = MicPrivacy::Answers().OffCount();
    if (MicPrivacy::Answers().Check(a.who) != Privacy::ALLOW) { send_error(c->sd, tag, PA_ERR_ACCESS); return; }
    uint8_t buf[1024]; int p = reply_header(buf, tag);
    int slot = -1;
    for (int i = 0; i < PulseServer::PA_MAX_STREAMS_PER_CLIENT; i++) {
        if (!c->streams[i].in_use) { slot = i; break; }
    }
    if (slot < 0) { send_error(c->sd, tag, PA_ERR_NORESOURCE); return; }
    Stream* s = &c->streams[slot];
    uint32_t fb = AudioFormat::FrameSize(pa_to_fmt(fmt), ch);
    if (fb == 0) { send_error(c->sd, tag, PA_ERR_INVALID); return; }
    if (maxlength == 0 || maxlength == 0xFFFFFFFFu) maxlength = 65536;
    if (maxlength > PA_ATTR_MAX) maxlength = PA_ATTR_MAX;
    uint64_t per64 = (uint64_t)rate * fb * 20 / 1000;
    if (per64 > PA_ATTR_MAX) per64 = PA_ATTR_MAX;
    uint32_t period = (uint32_t)per64;
    if (period == 0) period = fb;
    if (fragsize == 0 || fragsize == 0xFFFFFFFFu) fragsize = period;
    if (fragsize > maxlength) fragsize = maxlength;
    if (fragsize > 8192) fragsize = 8192;
    fragsize = (fragsize / fb) * fb;
    if (fragsize == 0) fragsize = fb;
    if (maxlength < fragsize) maxlength = fragsize;
    int cap = AudioServer::CaptureOpen(pa_to_fmt(fmt), rate, ch);
    if (cap == AudioServer::INVALID_CAPTURE) { send_error(c->sd, tag, PA_ERR_NOENTITY); return; }
    memset(s, 0, sizeof(*s));
    s->in_use = true;
    s->record = true;
    s->channel = g_next_channel++;
    s->sample_rate = rate;
    s->channels = ch;
    s->format = fmt;
    s->frame_bytes = fb;
    s->mixer_id = -1;
    s->capture_id = cap;
    s->fragsize = fragsize;
    s->tlength = maxlength;
    s->minreq = period;
    s->next_send_ms = Timer::GetRealMs64();
    s->cap_acc = 0;
    s->cap_l = s->cap_r = 0;
    s->who = a.who;
    s->offs = offs;
    s->owner_client = c->client_index;
    p += put_u32(buf + p, s->channel);
    p += put_u32(buf + p, s->channel);
    p += put_u32(buf + p, maxlength);
    p += put_u32(buf + p, fragsize);
    p += put_sample_spec(buf + p, fmt, ch, rate);
    p += put_channel_map_n(buf + p, ch);
    p += put_u32(buf + p, 0);
    p += put_string(buf + p, "alsa_input.kurono");
    p += put_bool(buf + p, false);
    if (c->version >= 13) p += put_usec(buf + p, 0);   // configured source latency
    send_packet(c->sd, buf, p);
    SerialLogger::Log("Pulse: record open fmt="); SerialLogger::LogDec((int)fmt);
    SerialLogger::Log(" rate="); SerialLogger::LogDec((int)rate);
    SerialLogger::Log(" ch="); SerialLogger::LogDec((int)ch);
    SerialLogger::Log(" frag="); SerialLogger::LogDec((int)fragsize);
    SerialLogger::Log("\r\n");
}

static int fill_source_output_record(uint8_t* buf, const Stream* s) {
    int p = 0;
    p += put_u32(buf + p, s->channel);
    p += put_string(buf + p, "Kurono microphone");
    p += put_u32(buf + p, 0xFFFFFFFFu);
    p += put_u32(buf + p, s->owner_client ? s->owner_client : 0xFFFFFFFFu);
    p += put_u32(buf + p, 0);
    p += put_sample_spec(buf + p, s->format, s->channels, s->sample_rate);
    p += put_channel_map_n(buf + p, s->channels);
    p += put_usec(buf + p, 0);
    p += put_usec(buf + p, 0);
    p += put_string(buf + p, "copy");
    p += put_string(buf + p, "kurono");
    p += put_proplist_empty(buf + p);   // v13+
    return p;
}

static void refuse_ask_locked() {
    g_ask.active = false;
    Client* c = find_client_by_id_locked(g_ask.client_id, g_ask.client_gen);
    if (c) send_error(c->sd, g_ask.tag, PA_ERR_ACCESS);
}

// the question was answered, or it is gone (switch off, program ended)
static void settle_ask_locked() {
    if (!g_ask.active) return;
    Privacy::Store& mic = MicPrivacy::Answers();
    Privacy::Question q;
    if (mic.Get(&q) && q.id == g_ask.question) return;
    if (mic.Check(g_ask.who) != Privacy::ALLOW) { refuse_ask_locked(); return; }
    g_ask.active = false;
    Client* c = find_client_by_id_locked(g_ask.client_id, g_ask.client_gen);
    if (c) open_record(c, g_ask);
}

void handle_request(Client* c, uint32_t cmd, uint32_t tag, const uint8_t* args,
                    int args_len) {
    if (g_pulse_trace) {
        SerialLogger::Log("Pulse: cmd="); SerialLogger::LogDec((int)cmd);
        SerialLogger::Log(" tag="); SerialLogger::LogDec((int)tag);
        SerialLogger::Log(" len="); SerialLogger::LogDec(args_len);
        SerialLogger::Log(" sd="); SerialLogger::LogDec(c->sd);
        SerialLogger::Log("\r\n");
    }
    uint8_t buf[1024];
    int p = reply_header(buf, tag);
    TagReader r{args, args_len, 0, true};
    switch (cmd) {
        case PA_COMMAND_AUTH: {
            // reply: u32 negotiated protocol version, the lower of the client's
            // and ours (15, or 12 with kurono.pulse.v15=0).
            uint32_t cv = PA_VERSION;
            if (rd_u32(r, &cv)) cv &= 0xFFFFu; else cv = PA_VERSION;
            uint32_t req = cv;
            uint32_t lim = g_pulse_v15 ? 15u : 12u;
            if (cv < 8) cv = 8;
            if (cv > lim) cv = lim;
            c->version = cv;
            if (g_pulse_trace) {
                SerialLogger::Log("Pulse: auth requested="); SerialLogger::LogDec((int)req);
                SerialLogger::Log(" negotiated="); SerialLogger::LogDec((int)cv);
                SerialLogger::Log(" cap="); SerialLogger::LogDec(g_pulse_v15 ? 15 : 12);
                SerialLogger::Log("\r\n");
            }
            p += put_u32(buf + p, cv);
            c->authed = true;
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_SET_CLIENT_NAME: {
            // v12 reply is EMPTY - the client_index field only exists from
            // v13, and sending it anyway desyncs libpulse's tag reader.
            // the request carries the client name string; keep it as the app
            // name for this client's mixer rows (Firefox, ...). (mixer)
            if (r.pos < r.len && r.p[r.pos] == PA_TAG_PROPLIST)
                rd_proplist_app(r, c->app, (int)sizeof(c->app));
            else
                rd_string_copy(r, c->app, (int)sizeof(c->app));
            if (c->version >= 13)
                p += put_u32(buf + p, c->client_index);
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_GET_SERVER_INFO: {
            p += put_string(buf + p, "kurono-pulse");     // server name
            p += put_string(buf + p, "12.0");             // server version
            p += put_string(buf + p, "user");             // username
            p += put_string(buf + p, "kurono");           // hostname
            p += put_sample_spec(buf + p, PA_SAMPLE_S16LE, 2, 48000);
            p += put_string(buf + p, "alsa_output.kurono");
            p += put_string(buf + p, "alsa_input.kurono");
            p += put_u32(buf + p, 1);                     // cookie
            if (c->version >= 15)
                p += put_channel_map_stereo(buf + p);     // v15+
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_GET_SINK_INFO:
        case PA_COMMAND_GET_SINK_INFO_LIST: {
            p += fill_sink_record(buf + p, false, c->version);
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_GET_SOURCE_INFO:
        case PA_COMMAND_GET_SOURCE_INFO_LIST: {
            p += fill_sink_record(buf + p, true, c->version);
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_GET_CLIENT_INFO_LIST:
        case PA_COMMAND_GET_CARD_INFO_LIST:
        case PA_COMMAND_GET_SINK_INPUT_INFO_LIST: {
            if (c->version < 15) { send_error(c->sd, tag, PA_ERR_NOTSUPPORTED); break; }
            send_packet(c->sd, buf, p);   // empty list: reply header only, eol
            break;
        }
        case PA_COMMAND_GET_SOURCE_OUTPUT_INFO: {
            uint32_t idx = 0xFFFFFFFFu;
            if (!rd_u32(r, &idx) || r.pos != r.len) { send_error(c->sd, tag, PA_ERR_INVALID); break; }
            Stream* s = find_stream(c, idx);
            if (!s || !s->record) { send_error(c->sd, tag, PA_ERR_NOENTITY); break; }
            p += fill_source_output_record(buf + p, s);
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_GET_SOURCE_OUTPUT_INFO_LIST: {
            if (c->version < 15) { send_error(c->sd, tag, PA_ERR_NOTSUPPORTED); break; }
            if (r.pos != r.len) { send_error(c->sd, tag, PA_ERR_INVALID); break; }
            static uint8_t lbuf[4096];
            int lp = reply_header(lbuf, tag);
            for (int i = 0; i < PulseServer::PA_MAX_CLIENTS; i++) {
                Client* cc = g_clients[i];
                if (!cc || !cc->in_use) continue;
                for (int j = 0; j < PulseServer::PA_MAX_STREAMS_PER_CLIENT; j++) {
                    Stream* s = &cc->streams[j];
                    if (!s->in_use || !s->record) continue;
                    int need = 128;
                    if (lp + need >= (int)sizeof(lbuf)) break;
                    lp += fill_source_output_record(lbuf + lp, s);
                }
            }
            send_packet(c->sd, lbuf, lp);
            break;
        }
        case PA_COMMAND_STAT: {
            p += put_u32(buf + p, 0);   // memblock count
            p += put_u32(buf + p, 0);   // memblock bytes
            p += put_u32(buf + p, 0);   // accumulated count
            p += put_u32(buf + p, 0);   // accumulated bytes
            p += put_u32(buf + p, 0);   // sample cache bytes
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_CREATE_PLAYBACK_STREAM: {
            // v12 request layout: sample_spec, channel_map, sink_index,
            // sink_name, maxlength, corked, tlength, prebuf, minreq,
            // syncid, cvolume.
            uint8_t  fmt = PA_SAMPLE_S16LE, ch = 2;
            uint32_t rate = 48000;
            uint32_t sink_index = 0, maxlength = 0, tlength = 0, prebuf = 0,
                     minreq = 0, syncid = 0;
            bool corked = false;
            // protocol v12 prefixes the request with the stream/media name
            // (upstream protocol-native.c: c->version < 13 reads a string
            // first). openal-soft's libpulse sends it; the in-tree pulsetest
            // client predates that and starts at the sample_spec, so accept
            // both shapes.
            if (r.pos < r.len && (r.p[r.pos] == PA_TAG_STRING || r.p[r.pos] == PA_TAG_STRING_NULL))
                rd_string_skip(r);
            rd_sample_spec(r, &fmt, &ch, &rate);
            rd_channel_map_skip(r);
            rd_u32(r, &sink_index);
            rd_string_skip(r);
            rd_u32(r, &maxlength);
            rd_bool(r, &corked);
            rd_u32(r, &tlength);
            rd_u32(r, &prebuf);
            rd_u32(r, &minreq);
            rd_u32(r, &syncid);
            rd_cvolume_skip(r);
            if (!r.ok || !pa_fmt_supported(fmt) || ch < 1 || ch > 6 ||
                rate < 4000 || rate > 192000) {
                SerialLogger::Log("Pulse: create stream rejected ok="); SerialLogger::LogDec(r.ok ? 1 : 0);
                SerialLogger::Log(" fmt="); SerialLogger::LogDec((int)fmt);
                SerialLogger::Log(" ch="); SerialLogger::LogDec((int)ch);
                SerialLogger::Log(" rate="); SerialLogger::LogDec((int)rate);
                SerialLogger::Log(" len="); SerialLogger::LogDec(args_len);
                SerialLogger::Log(" pos="); SerialLogger::LogDec(r.pos);
                SerialLogger::Log("\r\n");
                send_error(c->sd, tag, PA_ERR_INVALID);
                break;
            }
            int slot = -1;
            for (int i = 0; i < PulseServer::PA_MAX_STREAMS_PER_CLIENT; i++) {
                if (!c->streams[i].in_use) { slot = i; break; }
            }
            if (slot < 0) {
                send_error(c->sd, tag, PA_ERR_NORESOURCE);
                break;
            }
            // a dead client may still hold mixer slots if the audio process
            // has not run since it went away: reap before taking one.
            reap_dead_clients();
            Stream* s = &c->streams[slot];
            s->in_use      = true;
            s->channel     = g_next_channel++;
            s->sample_rate = rate;
            s->channels    = ch;
            s->format      = fmt;
            s->frame_bytes = AudioFormat::FrameSize(pa_to_fmt(fmt), ch);
            if (s->frame_bytes == 0) s->frame_bytes = 4;
            // sane negotiated attrs: honor the client's asks where present,
            // else default to ~85ms target with ~21ms requests.
            uint64_t per64 = (uint64_t)rate * s->frame_bytes * 21 / 1000;
            if (per64 < 1) per64 = 1;
            if (per64 > PA_ATTR_MAX) per64 = PA_ATTR_MAX;
            uint32_t period_bytes = (uint32_t)per64;
            const bool asked = tlength != 0 && tlength <= PA_ATTR_MAX;   // the program named a buffer size
            if (!asked) {
                uint64_t d = (uint64_t)period_bytes * 4;
                tlength = (uint32_t)(d > PA_ATTR_MAX ? PA_ATTR_MAX : d);
            }
            if (minreq == 0 || minreq == 0xFFFFFFFFu || minreq > tlength) minreq = period_bytes;
            if (minreq > tlength) minreq = tlength;
            // pulseaudio's own rule: all but one request. half the buffer left a stream that is
            // fed by its microphone only half of what it asked for as a cushion
            if (prebuf == 0xFFFFFFFFu) prebuf = g_pulse_prebuf_full ? tlength - minreq + s->frame_bytes : tlength / 2;
            if (prebuf > tlength) prebuf = tlength;
            if (maxlength == 0 || maxlength == 0xFFFFFFFFu || maxlength > PA_ATTR_MAX) {
                uint64_t d = (uint64_t)tlength * 8;
                maxlength = (uint32_t)(d > PA_ATTR_MAX ? PA_ATTR_MAX : d);
            }
            if (maxlength < tlength) maxlength = tlength;
            {
                uint64_t per_ms = (uint64_t)rate * s->frame_bytes / 1000;
                uint64_t floor = per_ms * g_pulse_min_tlength_ms;
                // the mixer holds 683 ms
                if (g_pulse_min_tlength_ms && floor <= PA_ATTR_MAX && tlength >= per_ms * 150 && tlength < floor) {
                    tlength = (uint32_t)(floor / s->frame_bytes * s->frame_bytes);
                    if (maxlength < tlength) maxlength = tlength;
                }
            }
            s->tlength = tlength;
            s->rate_t0 = 0;
            s->creep_t0 = 0;
            s->seen_underruns = 0;
            s->last_write_ms = s->last_gap_log_ms = 0;
            s->minreq  = minreq;
            s->requested_bytes = tlength;   // the initial `missing` grant
            s->written_bytes   = 0;
            s->drain_pending   = false;
            const char* app = c->app[0] ? c->app : "Pulse app";
            s->mixer_id = AudioServer::OpenStreamEx(app, "pulse", pa_to_fmt(fmt), rate, ch);
            if (s->mixer_id == AudioMixer::INVALID_STREAM) {
                s->in_use = false;
                send_error(c->sd, tag, PA_ERR_NORESOURCE);
                break;
            }
            if (g_pulse_prebuf && prebuf)
                AudioMixer::SetPrebuf(s->mixer_id, (uint32_t)((uint64_t)(prebuf / s->frame_bytes) * 48000u / (rate ? rate : 48000u)));
            {
                // under 150 ms is a conversation or a game: the card's queue goes short for it
                SpinLockCpuGuard guard(AudioServer::PumpLock());
                s->low = (asked || !g_pulse_trim_asked) && (uint64_t)tlength * 1000 < (uint64_t)rate * s->frame_bytes * 150;
                s->trims = 0; s->trim_from = 0;
                AudioMixer::SetLowLatency(s->mixer_id, s->low);
            }
            if (corked) AudioServer::PauseStream(s->mixer_id, true);
            // v12 reply: channel, stream_index, missing, maxlength, tlength,
            // prebuf, minreq, sample_spec, channel_map, dev_index, dev_name,
            // suspended. sample_spec echoes the CLIENT's negotiated spec.
            p += put_u32(buf + p, s->channel);
            p += put_u32(buf + p, s->channel);
            p += put_u32(buf + p, tlength);          // missing = fill me up
            p += put_u32(buf + p, maxlength);
            p += put_u32(buf + p, tlength);
            p += put_u32(buf + p, prebuf);
            p += put_u32(buf + p, minreq);
            p += put_sample_spec(buf + p, fmt, ch, rate);
            p += put_channel_map_n(buf + p, ch);
            p += put_u32(buf + p, 0);                // device index
            p += put_string(buf + p, "alsa_output.kurono");
            p += put_bool(buf + p, false);           // suspended
            if (c->version >= 13)
                p += put_usec(buf + p, 0);           // configured sink latency
            send_packet(c->sd, buf, p);
            SerialLogger::Log("Pulse: stream open fmt=");
            SerialLogger::LogDec((int)fmt);
            SerialLogger::Log(" rate=");
            SerialLogger::LogDec((int)rate);
            SerialLogger::Log(" ch=");
            SerialLogger::LogDec((int)ch);
            SerialLogger::Log(" tlength_ms="); SerialLogger::LogDec((int)((uint64_t)tlength * 1000 / ((uint64_t)rate * s->frame_bytes ? (uint64_t)rate * s->frame_bytes : 1)));
            SerialLogger::Log("\r\n");
            break;
        }
        case PA_COMMAND_CREATE_RECORD_STREAM: {
            uint8_t  fmt = PA_SAMPLE_S16LE, ch = 2;
            uint32_t rate = 48000;
            uint32_t source_index = 0xFFFFFFFFu, maxlength = 0, fragsize = 0;
            bool corked = false;
            // upstream protocol-native.c command_create_record_stream:
            // name only before v13; 7 flags from v12; v13 peak+adjust+proplist+direct,
            // v14 early_requests, v15 dont_inhibit_auto_suspend+fail_on_suspend.
            if (c->version < 13) rd_string_skip(r);
            rd_sample_spec(r, &fmt, &ch, &rate);
            rd_channel_map_skip(r);
            rd_u32(r, &source_index);
            rd_string_skip(r);
            rd_u32(r, &maxlength);
            rd_bool(r, &corked);
            rd_u32(r, &fragsize);
            if (c->version >= 12)
                for (int i = 0; i < 7; i++) { bool fl = false; rd_bool(r, &fl); }
            if (c->version >= 13) {
                bool peak = false, adjust = false; uint32_t direct = 0;
                rd_bool(r, &peak);
                rd_bool(r, &adjust);
                rd_proplist_app(r, nullptr, 0);
                rd_u32(r, &direct);
            }
            if (c->version >= 14) { bool early = false; rd_bool(r, &early); }
            if (c->version >= 15) { bool noin = false, fail = false; rd_bool(r, &noin); rd_bool(r, &fail); }
            if (!r.ok || r.pos != r.len || !pa_fmt_supported(fmt) || ch < 1 || ch > 6 ||
                rate < 4000 || rate > 192000) {
                SerialLogger::Log("Pulse: create record rejected\r\n");
                send_error(c->sd, tag, PA_ERR_INVALID);
                break;
            }
            if (!AudioServer::CaptureAvailable()) {
                send_error(c->sd, tag, PA_ERR_NOENTITY);
                break;
            }
            // without this check, two threads that write to one connection at once could reach here.
            if (!LinuxSyscall::KlsHeldHere()) { send_error(c->sd, tag, PA_ERR_ACCESS); break; }
            // the program that connected asks, not one that was handed its socket. a launcher
            // above it may have ended since, so the same process is enough.
            RecordAsk a = {};
            if (!Privacy::DescribeCurrent(&a.who) || !Privacy::SameCaller(a.who, c->conn)) {
                SerialLogger::Log("Pulse: record refused identity\r\n");
                send_error(c->sd, tag, PA_ERR_ACCESS);
                break;
            }
            a.client_id = c->client_index; a.client_gen = c->gen;
            a.tag = tag; a.fmt = fmt; a.ch = ch; a.rate = rate;
            a.maxlength = maxlength; a.fragsize = fragsize;
            Privacy::Verdict v = MicPrivacy::Answers().Ask(a.who, &a.question);
            if (v == Privacy::ALLOW) { open_record(c, a); break; }
            // refused, or another program's question is on the screen
            if (v == Privacy::DENY || !a.question) { send_error(c->sd, tag, PA_ERR_ACCESS); break; }
            ReapGuard rg;
            settle_ask_locked();
            if (g_ask.active) refuse_ask_locked();       // the same program asks anew: its first request ends
            a.active = true;
            g_ask = a;
            break;   // settle_ask_locked() replies
        }
        case PA_COMMAND_DELETE_RECORD_STREAM: {
            uint32_t chn = 0;
            if (rd_u32(r, &chn)) {
                for (int j = 0; j < PulseServer::PA_MAX_STREAMS_PER_CLIENT; j++) {
                    Stream* s = &c->streams[j];
                    if (s->in_use && s->record && s->channel == chn) {
                        if (s->capture_id >= 0) AudioServer::CaptureClose(s->capture_id);
                        s->in_use = false;
                        s->record = false;
                        s->capture_id = -1;
                    }
                }
            }
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_DELETE_PLAYBACK_STREAM: {
            uint32_t chn = 0;
            if (rd_u32(r, &chn)) {
                for (int j = 0; j < PulseServer::PA_MAX_STREAMS_PER_CLIENT; j++) {
                    Stream* s = &c->streams[j];
                    if (s->in_use && !s->record && s->channel == chn) {
                        if (s->mixer_id >= 0) {
                            AudioMixer::StreamStats sst = AudioMixer::GetStats(s->mixer_id);
                            SerialLogger::Log("Pulse: stream stats ch="); SerialLogger::LogDec((int)s->channel);
                            SerialLogger::Log(" client_bytes="); SerialLogger::LogDec((int)(s->written_bytes & 0x7FFFFFFF));
                            SerialLogger::Log(" frames_written="); SerialLogger::LogDec((int)(sst.frames_written & 0x7FFFFFFF));
                            SerialLogger::Log(" consumed="); SerialLogger::LogDec((int)(sst.frames_consumed & 0x7FFFFFFF));
                            SerialLogger::Log("\r\n");
                            if (s->drain_pending) { s->drain_pending = false; send_drain_reply(c->sd, s->drain_tag); }
                            AudioServer::CloseStream(s->mixer_id);
                        }
                        s->in_use = false;
                        s->mixer_id = -1;
                    }
                }
            }
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_DRAIN_PLAYBACK_STREAM: {
            uint32_t chn = 0;
            if (rd_u32(r, &chn)) {
                Stream* s = find_stream(c, chn);
                if (s && s->mixer_id >= 0) {
                    if (g_pulse_drain) {
                        // answered from Pace() once everything written has played. the
                        // stream stays usable, as pulseaudio keeps it
                        if (s->drain_pending) send_drain_reply(c->sd, s->drain_tag);
                        SpinLockCpuGuard guard(AudioServer::PumpLock());
                        AudioMixer::StartNow(s->mixer_id);
                        s->drain_pending = true; s->drain_tag = tag; s->drain_due_ms = 0;
                        break;
                    }
                    AudioServer::DrainStream(s->mixer_id);
                }
            }
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_CORK_PLAYBACK_STREAM: {
            uint32_t chn = 0;
            bool cork = false;
            if (rd_u32(r, &chn) && rd_bool(r, &cork)) {
                Stream* s = find_stream(c, chn);
                if (s && s->mixer_id >= 0) AudioServer::PauseStream(s->mixer_id, cork);
            }
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_GET_PLAYBACK_LATENCY: {
            // request: channel, client timeval. reply: sink usec, source
            // usec, playing, local timeval (echo), remote timeval, write
            // index, read index - everything cubeb needs to keep a/v sync.
            uint32_t chn = 0, tsec = 0, tusec = 0;
            rd_u32(r, &chn);
            rd_timeval(r, &tsec, &tusec);
            Stream* s = find_stream(c, chn);
            if (!s || s->mixer_id < 0) {
                send_error(c->sd, tag, PA_ERR_INVALID);
                break;
            }
            AudioMixer::StreamStats st = AudioMixer::GetStats(s->mixer_id);
            uint64_t backend_us = 0;
            {
                AudioBackend* be = AudioServer::ActiveBackend();
                if (be) {
                    __uint128_t q = (__uint128_t)be->QueuedFrames() * 1000000ull / 48000ull;
                    backend_us = q > ~(uint64_t)0 ? ~(uint64_t)0 : (uint64_t)q;
                }
            }
            // ring depth in usec at the internal rate + the dma queue.
            uint64_t ring_frames = st.frames_written > st.frames_consumed ? st.frames_written - st.frames_consumed : 0;
            if (g_pulse_lat_card) ring_frames = 0;
            __uint128_t sq = (__uint128_t)ring_frames * 1000000ull / 48000ull + backend_us;
            uint64_t sink_us = sq > ~(uint64_t)0 ? ~(uint64_t)0 : (uint64_t)sq;
            // client-byte read/write indices: internal frames scaled back to
            // the client's rate and frame size.
            uint64_t wr_bytes = s->written_bytes;
            uint64_t rd_bytes = consumed_client_bytes(s, st);
            if (rd_bytes > wr_bytes) rd_bytes = wr_bytes;
            bool playing = AudioMixer::GetState(s->mixer_id) == AudioMixer::STREAM_PLAYING ||
                           AudioMixer::GetState(s->mixer_id) == AudioMixer::STREAM_DRAINING;
            p += put_usec(buf + p, sink_us);
            p += put_usec(buf + p, 0);
            p += put_bool(buf + p, playing);
            p += put_timeval(buf + p, tsec, tusec);      // echo local
            p += put_timeval(buf + p, tsec, tusec);      // remote ~= local
            p += put_s64(buf + p, (int64_t)wr_bytes);
            p += put_s64(buf + p, (int64_t)rd_bytes);
            if (c->version >= 13) {
                p += put_u64(buf + p, 0);            // underrun_for
                p += put_u64(buf + p, 0);            // playing_for
            }
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_FLUSH_PLAYBACK_STREAM:
        case PA_COMMAND_TRIGGER_PLAYBACK_STREAM: {
            uint32_t chn = 0;
            if (g_pulse_drain && rd_u32(r, &chn)) {
                Stream* s = find_stream(c, chn);
                if (s && s->mixer_id >= 0) {
                    SpinLockCpuGuard guard(AudioServer::PumpLock());
                    if (cmd == PA_COMMAND_FLUSH_PLAYBACK_STREAM) AudioMixer::Flush(s->mixer_id);
                    else AudioMixer::StartNow(s->mixer_id);
                }
            }
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_SET_PLAYBACK_STREAM_NAME:
        case PA_COMMAND_CORK_RECORD_STREAM:
        case PA_COMMAND_FLUSH_RECORD_STREAM:
        case PA_COMMAND_SUBSCRIBE:
        case PA_COMMAND_EXIT: {
            send_packet(c->sd, buf, p);
            break;
        }
        case PA_COMMAND_GET_RECORD_LATENCY: {
            uint32_t chn = 0, tsec = 0, tusec = 0;
            rd_u32(r, &chn);
            rd_timeval(r, &tsec, &tusec);
            Stream* s = find_stream(c, chn);
            if (!s || !s->record) { send_error(c->sd, tag, PA_ERR_INVALID); break; }
            uint64_t frag_us = s->sample_rate ? ((uint64_t)s->fragsize * 1000000ull) / ((uint64_t)s->sample_rate * s->frame_bytes) : 0;
            p += put_usec(buf + p, 0);
            p += put_usec(buf + p, frag_us);
            p += put_bool(buf + p, s->capture_id >= 0);
            p += put_timeval(buf + p, tsec, tusec);
            p += put_timeval(buf + p, tsec, tusec);
            p += put_s64(buf + p, (int64_t)s->sent_bytes);
            p += put_s64(buf + p, (int64_t)s->sent_bytes);
            send_packet(c->sd, buf, p);
            break;
        }
        default: {
            // send NOTSUPPORTED: a fake empty success desyncs the client's tag reader when
            // it expects reply fields.
            send_error(c->sd, tag, PA_ERR_NOTSUPPORTED);
            break;
        }
    }
}

void drop_client(Client* c, const char* why);

// does a packet that these bytes complete need the linux layer's lock? sound itself and the
// questions asked all through a stream's life do not: a program's write waited for that
// lock as long as the pacing did.
bool needs_kls(int sd, const uint8_t* data, int len) {
    SpinLockCpuGuard srv(g_srv_lock);
    Client* c = find_client(sd);
    if (!c || !g_pulse_wrfree) return true;
    const int total = c->rx_len + len;
    auto at = [&](int i) -> uint8_t { return i < c->rx_len ? c->rx[i] : data[i - c->rx_len]; };
    auto u32 = [&](int i) { return ((uint32_t)at(i) << 24) | ((uint32_t)at(i + 1) << 16) | ((uint32_t)at(i + 2) << 8) | at(i + 3); };
    for (int p = 0; total - p >= 20;) {
        const uint32_t plen = u32(p);
        if (plen > sizeof(c->rx) - 20) return true;
        if (total - p < (int)(20 + plen)) return false;
        if (u32(p + 4) == 0xFFFFFFFFu && plen >= 10) {
            switch (u32(p + 21)) {
                case PA_COMMAND_GET_PLAYBACK_LATENCY: case PA_COMMAND_GET_RECORD_LATENCY:
                case PA_COMMAND_CORK_PLAYBACK_STREAM: case PA_COMMAND_FLUSH_PLAYBACK_STREAM:
                case PA_COMMAND_TRIGGER_PLAYBACK_STREAM: case PA_COMMAND_DRAIN_PLAYBACK_STREAM: break;
                default: return true;
            }
        }
        p += 20 + (int)plen;
    }
    return false;
}

void on_data(int sd, const uint8_t* data, int len, void* user) {
    (void)user;     // g_srv_lock is held: SetServerLock
    Client* c = find_client(sd);
    if (!c) return;
    // a request below may reap dead clients, and this one is dead as soon as a
    // reply to it fails: it stays until its packets here are read.
    c->busy = true;
    int copy = len;
    if (c->rx_len + copy > (int)sizeof(c->rx)) copy = (int)sizeof(c->rx) - c->rx_len;
    for (int i = 0; i < copy; i++) c->rx[c->rx_len + i] = data[i];
    c->rx_len += copy;

    int p = 0;
    while (c->rx_len - p >= 20) {
        uint32_t plen = be32(c->rx + p);
        if (plen > sizeof(c->rx) - 20) {
            // dropping the buffered bytes alone leaves the client connected with
            // its tag stream desynced: close it instead.
            SerialLogger::Log("Pulse: oversize packet len=");
            SerialLogger::LogDec((int)plen);
            SerialLogger::Log(" cap=");
            SerialLogger::LogDec((int)(sizeof(c->rx) - 20));
            SerialLogger::Log("\r\n");
            drop_client(c, "oversize packet");
            return;
        }
        if (c->rx_len - p < (int)(20 + plen)) break;
        uint32_t channel = be32(c->rx + p + 4);
        const uint8_t* payload = c->rx + p + 20;
        if (channel == 0xFFFFFFFFu) {
            // Command packet - payload is tagstruct(u32 cmd, u32 tag, ...)
            if (plen >= 10 && payload[0] == PA_TAG_U32 && payload[5] == PA_TAG_U32) {
                uint32_t cmd = be32(payload + 1);
                uint32_t tag = be32(payload + 6);
                handle_request(c, cmd, tag, payload + 10, (int)plen - 10);
            }
        } else {
            // Stream audio data - forward to the mixer through the LOCKED
            // server wrapper (this runs in the client's syscall context on
            // any cpu; unlocked mixer writes raced the pump).
            Stream* s = find_stream(c, channel);
            if (s && !s->record && s->mixer_id >= 0 && s->frame_bytes > 0) {
                uint32_t frames = plen / s->frame_bytes;
                if (frames > 0) {
                    AudioServer::WriteStream(s->mixer_id, payload, frames);
                    s->written_bytes += (uint64_t)frames * s->frame_bytes;
                    s->last_write_ms = Timer::GetRealMs();
                }
            }
        }
        p += 20 + plen;
    }
    if (p > 0) {
        int rem = c->rx_len - p;
        for (int i = 0; i < rem; i++) c->rx[i] = c->rx[p + i];
        c->rx_len = rem;
    }
    c->busy = false;
}

// release everything a client holds: its mixer streams, then its client
// record and the accepted (server-side) socket.
void drop_client_locked(Client* c, const char* why) {
    if (!c || !c->in_use) return;
    if (g_ask.active && g_ask.client_id == c->client_index && g_ask.client_gen == c->gen) {
        g_ask.active = false;
        MicPrivacy::Answers().Cancel(g_ask.question);
    }
    int nstreams = 0;
    for (int j = 0; j < PulseServer::PA_MAX_STREAMS_PER_CLIENT; j++) {
        Stream* s = &c->streams[j];
        if (!s->in_use) continue;
        if (s->record && s->capture_id >= 0) {
            SerialLogger::Log("Pulse: record stats ch="); SerialLogger::LogDec((int)s->channel);
            SerialLogger::Log(" sent_bytes="); SerialLogger::LogDec((int)(s->sent_bytes & 0x7FFFFFFF));
            SerialLogger::Log("\r\n");
            AudioServer::CaptureClose(s->capture_id);
        } else if (s->mixer_id >= 0) {
            AudioMixer::StreamStats sst = AudioMixer::GetStats(s->mixer_id);
            SerialLogger::Log("Pulse: stream stats ch="); SerialLogger::LogDec((int)s->channel);
            SerialLogger::Log(" client_bytes="); SerialLogger::LogDec((int)(s->written_bytes & 0x7FFFFFFF));
            SerialLogger::Log(" frames_written="); SerialLogger::LogDec((int)(sst.frames_written & 0x7FFFFFFF));
            SerialLogger::Log(" consumed="); SerialLogger::LogDec((int)(sst.frames_consumed & 0x7FFFFFFF));
            SerialLogger::Log("\r\n");
            AudioServer::CloseStream(s->mixer_id);
        }
        s->mixer_id = -1;
        s->capture_id = -1;
        s->record = false;
        s->in_use = false;
        nstreams++;
    }
    int sd = c->sd;
    c->in_use = false;
    for (int i = 0; i < PulseServer::PA_MAX_CLIENTS; i++) {
        if (g_clients[i] == c) { g_clients[i] = nullptr; break; }
    }
    c->next_dead = g_dead; g_dead = c;
    SerialLogger::Log("Pulse: client gone sd=");
    SerialLogger::LogDec(sd);
    SerialLogger::Log(" streams=");
    SerialLogger::LogDec(nstreams);
    SerialLogger::Log(" (");
    SerialLogger::Log(why);
    SerialLogger::Log(")\r\n");
}

ReapGuard::~ReapGuard() {
    Client* c = g_dead;
    g_dead = nullptr;
    g_reap_lock.Unlock();
    while (c) {
        Client* n = c->next_dead;
        if (c->sd >= 0) UnixSocket::Close(c->sd);
        KernelHeap::Free(c);
        c = n;
    }
}

void drop_client(Client* c, const char* why) {
    ReapGuard rg;
    drop_client_locked(c, why);
}

// poll the server side of a client socket for hang-up. a client that died or
// disconnected was never noticed, so its record, socket and mixer slots stayed taken forever.
void reap_dead_clients_locked() {
    for (int i = 0; i < PulseServer::PA_MAX_CLIENTS; i++) {
        Client* c = g_clients[i];
        if (!c || !c->in_use || c->busy) continue;
        if (c->tx_failed) { drop_client_locked(c, "tx short write"); continue; }
        UnixSocket::Credentials cr;
        if (UnixSocket::GetPeerCred(c->sd, &cr) != 0) drop_client_locked(c, "socket gone");
        else if (UnixSocket::PeerClosed(c->sd))     drop_client_locked(c, "peer closed");
    }
}

void reap_dead_clients() {
    ReapGuard guard;
    reap_dead_clients_locked();
}

void on_connect(int server_sd, int new_sd, void* user) {
    (void)server_sd; (void)user;
    UnixSocket::Credentials cr;
    Privacy::Who who = {};
    if (UnixSocket::GetPeerCred(new_sd, &cr) == 0) Privacy::DescribeTask(cr.pid, &who);
    bool have = false;
    Client* fresh = (Client*)KernelHeap::Alloc(sizeof(Client));
    if (fresh) {
        memset(fresh, 0, sizeof(Client));
        SpinLockCpuGuard srv(g_srv_lock);
        ReapGuard guard;
        reap_dead_clients_locked();
        have = add_client(fresh, new_sd, who) != nullptr;
    }
    if (fresh) KernelHeap::Free(fresh);
    if (!have) {
        SerialLogger::Log("Pulse: client table full, refusing sd=");
        SerialLogger::LogDec(new_sd);
        SerialLogger::Log("\r\n");
        UnixSocket::Close(new_sd);
        return;
    }
    SerialLogger::Log("Pulse: client connected sd=");
    SerialLogger::LogDec(new_sd);
    SerialLogger::Log("\r\n");
}

}  // namespace

namespace PulseServer {

// how much of real time a stream got in the last 10 s, in tenths of a percent: what the
// mixer took of a playback stream, what a program was sent of a recording.
static void rate_line(Stream* s, uint64_t bytes, uint32_t dry, uint32_t queued) {
    const uint64_t now = Timer::GetRealMs64();
    if (!s->record) {
        if (queued < s->level_min) s->level_min = queued;
        if (queued > s->level_max) s->level_max = queued;
    }
    if (s->rate_t0 && now - s->rate_t0 < 10000) return;
    if (s->rate_t0 && bytes != s->rate_bytes) {
        const uint64_t real = (now - s->rate_t0) * s->sample_rate * s->frame_bytes / 1000;
        SerialLogger::Log("[pulserate] ch="); SerialLogger::LogDec((int)s->channel);
        SerialLogger::Log(s->record ? " rec" : " play");
        SerialLogger::Log(" permille="); SerialLogger::LogDec((int)((bytes - s->rate_bytes) * 1000 / (real ? real : 1)));
        if (!s->record) {
            SerialLogger::Log(" written="); SerialLogger::LogDec((int)((s->written_bytes - s->rate_written) * 1000 / (real ? real : 1)));
            SerialLogger::Log(" dry="); SerialLogger::LogDec((int)(dry - s->rate_dry));
            SerialLogger::Log(" queued_ms="); SerialLogger::LogDec((int)(s->level_min / 48));
            SerialLogger::Log(".."); SerialLogger::LogDec((int)(s->level_max / 48));
        } else {
            SerialLogger::Log(" frag="); SerialLogger::LogDec((int)s->fragsize);
        }
        SerialLogger::Log("\r\n");
    }
    s->rate_t0 = now; s->rate_bytes = bytes; s->rate_written = s->written_bytes; s->rate_dry = dry;
    s->level_min = 0xFFFFFFFFu; s->level_max = 0;
}

void Init() {
    for (int i = 0; i < PA_MAX_CLIENTS; i++) g_clients[i] = nullptr;

    // kurono.r3audio=1: the ring-3 audiod owns the socket, not the kernel.
    if (!R3Audio::Enabled()) {
        g_listen_sd = UnixSocket::Create(UnixSocket::UNIX_SOCK_STREAM);
        if (g_listen_sd < 0) return;
        if (UnixSocket::Bind(g_listen_sd,
                             "/system/run/user/1000/pulse/native") < 0) return;
        UnixSocket::Listen(g_listen_sd, 16);
        UnixSocket::RegisterServer(g_listen_sd, on_connect, on_data, nullptr);
        UnixSocket::SetServerLock(g_listen_sd, &g_srv_lock, needs_kls);
    }

    KVFS::WriteString("/system/run/user/1000/pulse/cookie",
        "kurono-pulse-cookie-32bytes-of-padding-data\n");
    KVFS::WriteString("/system/run/user/1000/pulse/native.info",
        "kurono pulseaudio-compatible server v1\n"
        "default sink: alsa_output.kurono\n"
        "default source: alsa_input.kurono\n"
        "sample format: S16LE 48000Hz stereo\n");
    SerialLogger::Log(R3Audio::Enabled() ? "Pulse: in-kernel server OFF (r3audio)\r\n"
                                         : "Pulse: listening on /system/run/user/1000/pulse/native\r\n");
}

static void end_record(Client* c, Stream* s) {
    send_record_killed(c->sd, s->channel);
    if (s->capture_id >= 0) AudioServer::CaptureClose(s->capture_id);
    s->capture_id = -1;
    s->record = false;
    s->in_use = false;
}

static bool may_record(const Stream* s) {
    Privacy::Store& mic = MicPrivacy::Answers();
    return mic.Check(s->who) == Privacy::ALLOW && mic.OffCount() == s->offs;
}

static bool g_fastpace = true;
bool FastPace() { return g_fastpace; }
void SetFastPace(bool on) { g_fastpace = on; }

void Housekeep() {
    static uint64_t swept;
    const bool sweep = Timer::GetRealMs64() - swept >= 100;
    if (sweep) { swept = Timer::GetRealMs64(); MicPrivacy::Answers().Sweep(false); }
    SpinLockCpuGuard srv(g_srv_lock);
    {
        ReapGuard rg;
        reap_dead_clients_locked();
        settle_ask_locked();
    }
    if (!sweep) return;
    for (int i = 0; i < PA_MAX_CLIENTS; i++) {
        Client* c = g_clients[i];
        if (!c || !c->in_use) continue;
        for (int j = 0; j < PA_MAX_STREAMS_PER_CLIENT; j++) {
            Stream* s = &c->streams[j];
            // the program ended but somebody else holds its socket: its yes is not theirs
            if (s->in_use && s->record && s->capture_id >= 0 && !Privacy::Alive(s->who.self) && !Privacy::Alive(s->who.tree))
                end_record(c, s);
        }
    }
}

void Pace() {
    SpinLockCpuGuard srv(g_srv_lock);
    {
        // the longest wait between two visits in the last second or so
        static uint32_t worst, since;
        uint32_t now = Timer::GetRealMs();
        if (g_pace_prev_ms && now - g_pace_prev_ms > worst) worst = now - g_pace_prev_ms;
        g_pace_prev_ms = now;
        g_pace_late_ms = worst;
        if (now - since > 1000u) { since = now; worst = 0; }
    }
    static int16_t g_pace_raw[AudioServer::CAPTURE_MAX_SRC_FRAMES * 2];
    static uint8_t g_pace_pkt[8192];
    for (int i = 0; i < PA_MAX_CLIENTS; i++) {
        Client* c = g_clients[i];
        if (!c || !c->in_use || c->tx_failed) continue;
        tx_flush(c);
        for (int j = 0; j < PA_MAX_STREAMS_PER_CLIENT; j++) {
            Stream* s = &c->streams[j];
            if (!s->in_use) continue;
            if (s->record) {
                if (s->capture_id < 0) continue;
                if (!may_record(s)) { end_record(c, s); continue; }
                rate_line(s, s->sent_bytes, 0, 0);
                for (int burst = 0; burst < 16; burst++) {
                    uint64_t now = Timer::GetRealMs64();
                    if (!g_pulse_rec_due && now < s->next_send_ms) break;
                    uint32_t rate = s->sample_rate ? s->sample_rate : 48000;
                    uint32_t frames = s->frame_bytes ? s->fragsize / s->frame_bytes : 0;
                    if (frames == 0) frames = 1;
                    if (frames > 2048) frames = 2048;
                    uint32_t need = (uint32_t)(((uint64_t)s->cap_acc + (uint64_t)frames * 48000ull) / rate);
                    if (need > AudioServer::CAPTURE_MAX_SRC_FRAMES) {
                        uint64_t max_total = (uint64_t)AudioServer::CAPTURE_MAX_SRC_FRAMES * (uint64_t)rate;
                        uint64_t mf = max_total > s->cap_acc ? (max_total - s->cap_acc) / 48000ull : 1;
                        if (mf < 1) mf = 1;
                        frames = (uint32_t)mf;
                        if (frames > 2048) frames = 2048;
                        need = (uint32_t)(((uint64_t)s->cap_acc + (uint64_t)frames * 48000ull) / rate);
                    }
                    uint32_t got = 0;
                    {
                        SpinLockCpuGuard guard(AudioServer::PumpLock());
                        if (!s->in_use || s->capture_id < 0) break;
                        // a microphone that stands still is replaced by silence at the clock's pace
                        if (g_pulse_rec_due && AudioServer::CaptureAvailLocked(s->capture_id) < need && now < s->next_send_ms) break;
                        got = AudioServer::CaptureReadRawLocked(s->capture_id, g_pace_raw, need);
                    }
                    for (uint32_t k = got; k < need; k++) {
                        g_pace_raw[k * 2] = 0;
                        g_pace_raw[k * 2 + 1] = 0;
                    }
                    AudioServer::CaptureConvert(g_pace_raw, need, g_pace_pkt, frames,
                                                pa_to_fmt(s->format), s->channels, rate,
                                                &s->cap_acc, &s->cap_l, &s->cap_r);
                    uint32_t bytes = frames * s->frame_bytes;
                    if (bytes > sizeof(g_pace_pkt))
                        bytes = (uint32_t)sizeof(g_pace_pkt) / s->frame_bytes * s->frame_bytes;
                    if (!may_record(s)) { end_record(c, s); break; }     // the last look before it leaves
                    send_memblock_packet(c->sd, s->channel, 0, g_pace_pkt, (int)bytes);
                    s->sent_bytes += bytes;
                    // the fragment's real time, carried in microseconds. rounding
                    // each one up to a whole millisecond (1024 frames at 48 kHz became
                    // 22 ms for 21.3) read the microphone 3 % slower than it records:
                    // the capture ring overflowed and the voice lost pieces all the time.
                    uint64_t period_us = ((uint64_t)frames * 1000000ull) / rate;
                    if (!g_pulse_rec_exact) period_us = (((uint64_t)frames * 1000ull + rate - 1) / rate) * 1000ull;
                    if (period_us < 1000) period_us = 1000;
                    if (g_pulse_rec_due) {
                        const uint64_t wait = got == need ? (period_us * 3 > 60000 ? period_us * 3 : 60000) : period_us;
                        s->next_send_ms = now + wait / 1000ull;
                        if (got < need) break;
                        continue;
                    }
                    if (s->next_send_ms == 0 || now > s->next_send_ms + 500)
                        s->next_send_us = now * 1000ull + period_us;
                    else
                        s->next_send_us += period_us;
                    s->next_send_ms = s->next_send_us / 1000ull;
                    break;
                }
                continue;
            }
            SpinLockCpuGuard guard(AudioServer::PumpLock());
            if (!s->in_use || s->mixer_id < 0) continue;
            AudioMixer::StreamStats st = AudioMixer::GetStats(s->mixer_id);
            if (s->drain_pending && st.frames_consumed >= st.frames_written) {
                // the mixer has taken it all; now wait out what the device still holds
                uint64_t now = Timer::GetRealMs64();
                if (!s->drain_due_ms) {
                    AudioBackend* be = AudioServer::ActiveBackend();
                    s->drain_due_ms = now + (be ? (uint64_t)be->QueuedFrames() * 1000u / 48000u : 0);
                }
                if (now >= s->drain_due_ms && c->tx_count == 0) {
                    s->drain_pending = false;
                    send_drain_reply(c->sd, s->drain_tag);
                }
            }
            if (st.underruns != s->seen_underruns) {
                uint32_t now = Timer::GetRealMs();
                uint32_t n = st.underruns - s->seen_underruns;
                s->seen_underruns = st.underruns;
                // only while the program was still writing: the end of a
                // clip runs dry too. one line a second at most.
                if (!s->drain_pending && s->last_write_ms && now - s->last_write_ms < 1000u &&
                    now - s->last_gap_log_ms >= 1000u) {
                    s->last_gap_log_ms = now;
                    uint64_t per_ms = (uint64_t)s->sample_rate * s->frame_bytes / 1000;
                    SerialLogger::Log("[pulsegap] ch="); SerialLogger::LogDec((int)s->channel);
                    SerialLogger::Log(" dry_periods="); SerialLogger::LogDec((int)n);
                    SerialLogger::Log(" tlength_ms="); SerialLogger::LogDec((int)(per_ms ? s->tlength / per_ms : 0));
                    SerialLogger::Log(" queued_ms="); SerialLogger::LogDec((int)((st.frames_written - st.frames_consumed) / 48));
                    SerialLogger::Log(" since_write_ms="); SerialLogger::LogDec((int)(now - s->last_write_ms));
                    SerialLogger::Log(" pace_late_ms="); SerialLogger::LogDec((int)g_pace_late_ms);
                    SerialLogger::Log("\r\n");
                }
            }
            uint64_t consumed_client = consumed_client_bytes(s, st);
            rate_line(s, consumed_client, st.underruns, (uint32_t)(st.frames_written - st.frames_consumed));
            // a stream fed by its microphone writes whether we ask or not. after a hold-up
            // everything arrives at once and would stay queued for the rest of the call:
            // what never got below the asked size in 2 s is cut out.
            {
                const uint32_t lvl = (uint32_t)(st.frames_written - st.frames_consumed);
                const uint32_t tl = (uint32_t)((uint64_t)s->tlength / s->frame_bytes * 48000u / s->sample_rate);
                const uint64_t now = Timer::GetRealMs64();
                if (!s->creep_t0 || lvl < s->creep_min) s->creep_min = lvl;
                if (!s->creep_t0) s->creep_t0 = now;
                else if (now - s->creep_t0 >= 2000) {
                    // a program that named no size, or that fills up again to the same depth after
                    // every cut, keeps that much on purpose: cutting it is sound lost for good.
                    const bool deep = g_pulse_trim && s->low && s->creep_min > tl + 480;
                    if (s->trim_from && ++s->trim_age > 3) { s->trim_from = 0; s->trims = 0; }   // stayed low: a call
                    const bool back = deep && s->trim_from && lvl >= s->trim_from - s->trim_from / 10;
                    if (back && ++s->trims >= 2) {
                        s->low = false;
                        SerialLogger::Log("[pulsetrim] ch="); SerialLogger::LogDec((int)s->channel);
                        SerialLogger::Log(" keeps "); SerialLogger::LogDec((int)(s->creep_min / 48));
                        SerialLogger::Log(" ms by itself, left alone\r\n");
                    } else if (deep) {
                        if (g_pulse_trim_asked) { s->trim_from = s->creep_min; s->trim_age = 0; }
                        const uint32_t n = AudioMixer::TrimTo(s->mixer_id, lvl - (s->creep_min - tl * 3 / 4));
                        SerialLogger::Log("[pulsetrim] ch="); SerialLogger::LogDec((int)s->channel);
                        SerialLogger::Log(" ms="); SerialLogger::LogDec((int)(n / 48)); SerialLogger::Log("\r\n");
                    }
                    s->creep_t0 = 0;
                }
            }
            uint64_t target = consumed_client + s->tlength;
            if (g_pulse_trace) {
                static uint64_t s_last_ms[PA_MAX_CLIENTS][PA_MAX_STREAMS_PER_CLIENT];
                uint64_t now = Timer::GetRealMs64();
                if (now - s_last_ms[i][j] >= 1000) {
                    s_last_ms[i][j] = now;
                    SerialLogger::Log("Pulse: pace ch="); SerialLogger::LogDec((int)s->channel);
                    SerialLogger::Log(" wr="); SerialLogger::LogDec((int)(s->written_bytes & 0x7FFFFFFF));
                    SerialLogger::Log(" req="); SerialLogger::LogDec((int)(s->requested_bytes & 0x7FFFFFFF));
                    SerialLogger::Log(" cons="); SerialLogger::LogDec((int)(consumed_client & 0x7FFFFFFF));
                    SerialLogger::Log(" ring="); SerialLogger::LogDec((int)((st.frames_written - st.frames_consumed) & 0x7FFFFFFF));
                    SerialLogger::Log(" tl="); SerialLogger::LogDec((int)s->tlength);
                    SerialLogger::Log(" mr="); SerialLogger::LogDec((int)s->minreq);
                    SerialLogger::Log(" ovf="); SerialLogger::LogDec((int)st.overflows);
                    SerialLogger::Log(" und="); SerialLogger::LogDec((int)st.underruns);
                    SerialLogger::Log(" state="); SerialLogger::LogDec((int)AudioMixer::GetState(s->mixer_id));
                    SerialLogger::Log("\r\n");
                }
            }
            if (target > s->requested_bytes &&
                target - s->requested_bytes >= s->minreq &&
                c->tx_count == 0) {      // a client that does not read is asked later, not dropped
                uint32_t ask = (uint32_t)(target - s->requested_bytes);
                send_request(c->sd, s->channel, ask);
                s->requested_bytes = target;
            }
        }
    }
}

int ListenSd() { return g_listen_sd; }

int ClientCount() {
    int n = 0;
    for (int i = 0; i < PA_MAX_CLIENTS; i++) if (g_clients[i] && g_clients[i]->in_use) n++;
    return n;
}
int StreamCount() {
    int n = 0;
    for (int i = 0; i < PA_MAX_CLIENTS; i++) {
        Client* c = g_clients[i];
        if (!c || !c->in_use) continue;
        for (int j = 0; j < PA_MAX_STREAMS_PER_CLIENT; j++) {
            if (c->streams[j].in_use) n++;
        }
    }
    return n;
}

}  // namespace PulseServer
// end of file.
