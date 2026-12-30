// media_audio.cpp: MpAudio (see media_audio.h)
#include "media_audio.h"
#include "../kui/kui.h"
#ifdef KUI_BACKEND_WAYLAND
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "media_spawn.h"
#else
#include "../media/codec.h"
#endif

namespace MpAudio {

static int      g_id = -1;          // kui::Audio stream, -1 = none
static int      g_rate = 0;
static int      g_ch = 2;
static bool     g_paused = false;
static int      g_vol = 80;
static int64_t  g_frames_out = 0;   // frames handed to the stream
static int      g_start_ms = 0;     // where in the file the stream began
static int      g_dur_ms = 0;
static bool     g_finished = false;
static char     g_err[96];
static int      g_last_queued = -1;
static uint32_t g_queued_ms = 0;    // when the queue last shrank, so a stuck estimate cannot hang the end

static void set_err(const char* s) {
    int i = 0;
    while (s[i] && i < (int)sizeof(g_err) - 1) { g_err[i] = s[i]; i++; }
    g_err[i] = 0;
}

static bool open_stream() {
    g_id = kui::Audio::OpenNamed("Media Player", g_rate, g_ch);
    if (g_id <= 0) { g_id = -1; set_err("No sound device."); return false; }
    kui::Audio::SetVolume(g_id, g_vol);
    if (g_paused) kui::Audio::Pause(g_id, true);
    return true;
}

// the source ran out: true once the device has played what it was given
static void check_drained() {
    if (g_paused) { g_queued_ms = 0; return; }
    int q = g_id > 0 ? kui::Audio::Queued(g_id) : 0;
    uint32_t now = kui::NowMs();
    if (q != g_last_queued || !g_queued_ms) { g_last_queued = q; g_queued_ms = now; }
    if (q <= 0 || now - g_queued_ms > 1000) g_finished = true;
}

#ifdef KUI_BACKEND_WAYLAND

static pid_t    g_pid = -1;
static int      g_out = -1, g_log = -1;     // the decoder's stdout and stderr
static uint8_t  g_buf[65536];
static int      g_len = 0;
static bool     g_header = false, g_eof = false;
static char     g_text[4096];               // the end of the decoder's messages
static int      g_text_n = 0;
static char     g_codec[24];

static void kill_decoder() {
    if (g_out >= 0) { kui::WatchFd(g_out, false); close(g_out); g_out = -1; }
    if (g_log >= 0) { close(g_log); g_log = -1; }
    if (g_pid > 0) { mp_end(g_pid); g_pid = -1; }
}

// the duration and the codec from what the decoder says about the input
static void read_log() {
    if (g_log < 0) return;
    char tmp[1024];
    for (;;) {
        ssize_t n = read(g_log, tmp, sizeof(tmp));
        if (n <= 0) break;
        if (g_text_n + (int)n > (int)sizeof(g_text) - 1) {
            int keep = (int)sizeof(g_text) - 1 - (int)n;
            memmove(g_text, g_text + g_text_n - keep, (size_t)keep);
            g_text_n = keep;
        }
        memcpy(g_text + g_text_n, tmp, (size_t)n);
        g_text_n += (int)n;
        g_text[g_text_n] = 0;
        if (!g_dur_ms) {
            const char* d = strstr(g_text, "Duration: ");
            int h = 0, m = 0, s = 0, cs = 0;
            if (d && sscanf(d + 10, "%d:%d:%d.%d", &h, &m, &s, &cs) == 4) g_dur_ms = ((h * 60 + m) * 60 + s) * 1000 + cs * 10;
        }
        if (!g_codec[0]) {
            const char* a = strstr(g_text, "Audio: ");
            if (a) {
                int i = 0; a += 7;
                while (a[i] && a[i] != ' ' && a[i] != ',' && a[i] != '\n' && i < (int)sizeof(g_codec) - 1) { g_codec[i] = a[i]; i++; }
                g_codec[i] = 0;
            }
        }
    }
}

// why nothing came out, in words for the window
static void explain() {
    read_log();
    if (strstr(g_text, "matches no streams")) set_err("This file has no sound.");
    else if (strstr(g_text, "Permission denied") || strstr(g_text, "Input/output error")) set_err("The file could not be read.");
    else if (strstr(g_text, "No such file")) set_err("The file is gone.");
    else if (g_codec[0] && (strstr(g_text, "Decoder (codec") || strstr(g_text, "not found for input") || strstr(g_text, "Unsupported codec"))) {
        snprintf(g_err, sizeof(g_err), "The %s format is not supported.", g_codec);
    } else if (strstr(g_text, "Invalid data")) set_err("Not a sound file, or it is damaged.");
    else set_err("The file could not be decoded.");
    if (g_text_n) fprintf(stderr, "[media] decoder: %s\n", g_text + (g_text_n > 400 ? g_text_n - 400 : 0));
}

bool Start(const char* path, int at_sec) {
    Stop();
    g_err[0] = 0;
    if (access(path, R_OK) != 0) { set_err(errno == ENOENT ? "The file is gone." : "The file could not be read."); return false; }
    if (access("/usr/bin/ffmpeg", X_OK) != 0) { set_err("The sound decoder is not installed."); return false; }
    char ss[16];
    snprintf(ss, sizeof(ss), "%d", at_sec > 0 ? at_sec : 0);
    char* av[] = { (char*)"ffmpeg", (char*)"-nostdin", (char*)"-hide_banner", (char*)"-nostats", (char*)"-ss", ss,
                   (char*)"-i", (char*)path, (char*)"-map", (char*)"0:a:0", (char*)"-vn",
                   (char*)"-af", (char*)"aformat=sample_rates=8000|11025|16000|22050|24000|32000|44100|48000:channel_layouts=stereo",
                   (char*)"-c:a", (char*)"pcm_s16le", (char*)"-f", (char*)"wav", (char*)"pipe:1", nullptr };
    g_pid = mp_spawn(av, &g_out, &g_log);
    if (g_pid < 0) { g_pid = -1; set_err("The decoder could not start."); return false; }
    fcntl(g_out, F_SETFL, O_NONBLOCK);
    fcntl(g_log, F_SETFL, O_NONBLOCK);
    g_start_ms = (at_sec > 0 ? at_sec : 0) * 1000;
    kui::WatchFd(g_out, true);
    return true;
}

// the wav header: fmt gives the rate, the samples start after the data tag
static bool parse_header() {
    if (g_len < 12) return false;
    if (memcmp(g_buf, "RIFF", 4) || memcmp(g_buf + 8, "WAVE", 4)) { set_err("The file could not be decoded."); return false; }
    int pos = 12;
    while (pos + 8 <= g_len) {
        uint32_t sz = (uint32_t)g_buf[pos + 4] | ((uint32_t)g_buf[pos + 5] << 8) | ((uint32_t)g_buf[pos + 6] << 16) | ((uint32_t)g_buf[pos + 7] << 24);
        if (!memcmp(g_buf + pos, "data", 4)) {
            pos += 8;
            memmove(g_buf, g_buf + pos, (size_t)(g_len - pos));
            g_len -= pos;
            return g_rate > 0;
        }
        if (sz > 4096) return false;
        if (!memcmp(g_buf + pos, "fmt ", 4) && pos + 8 + 16 <= g_len) {
            g_ch = g_buf[pos + 10];
            g_rate = (int)((uint32_t)g_buf[pos + 12] | ((uint32_t)g_buf[pos + 13] << 8) | ((uint32_t)g_buf[pos + 14] << 16));
        }
        pos += 8 + (int)sz + (int)(sz & 1);
    }
    return false;
}

void Pump() {
    if (g_finished || (g_pid <= 0 && g_id <= 0)) return;
    read_log();
    if (g_paused) return;
    for (int guard = 0; guard < 16; guard++) {
        bool moved = false;
        if (!g_eof && g_out >= 0 && g_len < (int)sizeof(g_buf)) {
            ssize_t n = read(g_out, g_buf + g_len, sizeof(g_buf) - (size_t)g_len);
            if (n > 0) { g_len += (int)n; moved = true; }
            else if (n == 0 || (errno != EAGAIN && errno != EINTR)) { g_eof = true; kui::WatchFd(g_out, false); }
        }
        if (!g_header) {
            if (parse_header()) { g_header = true; if (!open_stream()) { kill_decoder(); return; } }
        }
        if (g_header && g_id > 0) {
            int fb = g_ch * 2;
            int frames = g_len / fb;
            if (frames > 4096) frames = 4096;
            if (frames > 0) {
                static int16_t tmp[4096 * 2];
                memcpy(tmp, g_buf, (size_t)(frames * fb));
                int took = kui::Audio::Write(g_id, tmp, frames);
                if (took > 0) {
                    g_frames_out += took;
                    g_len -= took * fb;
                    memmove(g_buf, g_buf + took * fb, (size_t)g_len);
                    moved = true;
                }
            }
        }
        if (!moved) break;
    }
    // the stream is full: a readable pipe would only spin the loop, the frame timer comes back
    if (g_out >= 0 && !g_eof) kui::WatchFd(g_out, g_len < (int)sizeof(g_buf));
    if (g_eof) {
        if (!g_header || !g_frames_out) {
            if (!g_err[0]) explain();
            Stop();
        } else if (g_len < g_ch * 2) {
            check_drained();
        }
    }
}

#else   // the in-kernel fallback window

static int16_t* g_pcm = nullptr;
static int      g_total = 0, g_pos = 0;

bool Start(const char* path, int at_sec) {
    Stop();
    g_err[0] = 0;
    int size = kui::Fs::FileSize(path);
    if (size <= 0) { set_err("The file is gone."); return false; }
    if (size > 8 * 1024 * 1024) { set_err("Too large for this window."); return false; }
    uint8_t* file = (uint8_t*)kui::Alloc((size_t)size);
    if (!file) { set_err("Not enough memory."); return false; }
    int rd = kui::Fs::ReadFile(path, file, size);
    CodecType t = rd > 0 ? CodecRegistry::Detect(file, rd) : CODEC_UNKNOWN;
    AudioBuffer a = { nullptr, 0, 0, 0, 16, false };
    if (t == CODEC_WAV || t == CODEC_MP3 || t == CODEC_FLAC) a = CodecRegistry::DecodeAudio(file, rd);
    kui::Free(file);
    if (!a.valid || a.length <= 0 || a.sample_rate <= 0 || a.channels < 1 || a.channels > 2) {
        CodecRegistry::FreeAudioBuffer(a);
        set_err("This format cannot be played here.");
        return false;
    }
    g_pcm = a.samples;
    g_rate = a.sample_rate; g_ch = a.channels;
    g_total = a.length / (2 * g_ch);
    g_dur_ms = (int)((int64_t)g_total * 1000 / g_rate);
    g_start_ms = at_sec * 1000;
    g_pos = at_sec * g_rate;
    if (g_pos > g_total || g_pos < 0) g_pos = 0;
    return open_stream();
}

void Pump() {
    if (g_finished || g_id <= 0 || !g_pcm || g_paused) return;
    for (int guard = 0; guard < 8 && g_pos < g_total; guard++) {
        int want = g_total - g_pos;
        if (want > 4096) want = 4096;
        int took = kui::Audio::Write(g_id, g_pcm + (size_t)g_pos * g_ch, want);
        if (took <= 0) break;
        g_pos += took;
        g_frames_out += took;
    }
    if (g_pos >= g_total) check_drained();
}

#endif

void Stop() {
#ifdef KUI_BACKEND_WAYLAND
    kill_decoder();
    g_len = 0; g_header = false; g_eof = false; g_text_n = 0; g_text[0] = 0; g_codec[0] = 0;
#else
    if (g_pcm) { AudioBuffer a = { g_pcm, 0, 0, 0, 16, false }; CodecRegistry::FreeAudioBuffer(a); }
    g_pcm = nullptr; g_total = 0; g_pos = 0;
#endif
    if (g_id > 0) kui::Audio::Close(g_id);
    g_id = -1;
    g_rate = 0; g_paused = false; g_frames_out = 0; g_start_ms = 0; g_dur_ms = 0;
    g_finished = false; g_last_queued = -1; g_queued_ms = 0;
}

void Pause(bool on) {
    g_paused = on;
    if (g_id > 0) kui::Audio::Pause(g_id, on);
}

void SetMasterVolume(int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    g_vol = pct;
    if (g_id > 0) kui::Audio::SetVolume(g_id, pct);
}

bool Active() {
#ifdef KUI_BACKEND_WAYLAND
    return g_pid > 0 || g_id > 0;
#else
    return g_id > 0;
#endif
}
bool Finished() { return g_finished; }
int  DurationMs() { return g_dur_ms; }
const char* Error() { return g_err; }

int PositionMs() {
    if (g_id <= 0 || g_rate <= 0) return g_start_ms;
    int64_t heard = g_frames_out - kui::Audio::Queued(g_id);
    if (heard < 0) heard = 0;
    return g_start_ms + (int)(heard * 1000 / g_rate);
}

}  // namespace MpAudio

// end of file.
