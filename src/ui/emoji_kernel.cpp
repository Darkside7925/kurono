//  see emoji_kernel.h. the daily kernel links none of the packs: they are root files on the
//  KURONO partition, read when needed. the installer kernel links them (to write them onto a
//  new partition) and reads the linked copy.
#include "emoji_kernel.h"
#include "emoji.h"
#include "clipboard_ui.h"
#include "font.h"
#include "../drivers/timer.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../system/kasset.h"
#include "../fs/kvfs.h"
#include "../kernel/types.h"
#include "../proc/scheduler.h"
#include "../drivers/graphics.h"
#include "window_manager.h"

extern "C" {
    extern const unsigned char _binary_kurono_emojipak_start[] __attribute__((weak));
    extern const unsigned char _binary_kurono_emojipak_end[]   __attribute__((weak));
    extern const unsigned char _binary_kurono_fallbkpak_start[] __attribute__((weak));
    extern const unsigned char _binary_kurono_fallbkpak_end[]   __attribute__((weak));
    extern const unsigned char _binary_kurono_notoemoji_start[] __attribute__((weak));
    extern const unsigned char _binary_kurono_notoemoji_end[]   __attribute__((weak));
}

namespace {

struct Pack { const char* name83; const unsigned char* start; const unsigned char* end; };
Pack pack(int i) {
    if (i == Emoji::PAK_EMOJI)
        return { "EMOJI   PAK", _binary_kurono_emojipak_start, _binary_kurono_emojipak_end };
    return { "FALLBK  PAK", _binary_kurono_fallbkpak_start, _binary_kurono_fallbkpak_end };
}

bool read_pack(int which, uint64_t off, void* dst, uint32_t len) {
    Pack p = pack(which);
    if (KAsset::Linked(p.start, p.end)) {
        uint64_t n = (uint64_t)(p.end - p.start);
        if (off > n || len > n - off) return false;
        memcpy(dst, p.start + off, len);
        return true;
    }
    return DiskLog::ReadRootFileAt(p.name83, off, dst, len) == (int64_t)len;
}

// the worker: reads and unpacks, then sleeps until poked
Process* g_worker = nullptr;
volatile int g_wanted = 0;
bool g_spawn_failed = false;

void worker_main() {
    for (;;) {
        __atomic_store_n(&g_wanted, 0, __ATOMIC_RELEASE);
        while (Emoji::Work() || ClipboardUI::Work()) Scheduler::YieldNow();
        Scheduler::SleepMs(__atomic_load_n(&g_wanted, __ATOMIC_ACQUIRE) ? 1 : 1000);
    }
}
void kick() {
    __atomic_store_n(&g_wanted, 1, __ATOMIC_RELEASE);
    if (g_worker) Scheduler::PokeSleeper(g_worker);
}
uint32_t clock_ms() { return Timer::GetRealMs(); }

const uint32_t IDLE_AFTER_MS = 4000;

}  // namespace

namespace EmojiKernel {

void Init(bool enabled) {
    Emoji::SetEnabled(enabled);
    Emoji::SetReader(read_pack);
    Emoji::SetWorker(kick, clock_ms);
    if (!enabled) SerialLogger::Log("[emoji] off (kurono.emoji=0)\r\n");
}

void PublishForRing3() {
    if (!Emoji::Enabled()) return;
    static const char* const path[2] = { "/system/share/fonts/kurono/EMOJI.PAK", "/system/share/fonts/kurono/FALLBK.PAK" };
    for (int i = 0; i < 2; i++) {
        if (KVFS::Exists(path[i])) continue;
        Pack p = pack(i);
        KAsset::EnsureVfsFile(path[i], p.name83, p.start, p.end);
    }
}

void PublishForFirefox() {
    if (!Emoji::Enabled()) return;
    KVFS::Mkdirs("/system/fonts/emoji");
    KVFS::Mkdirs("/system/fonts/fallback");
    bool emoji = KVFS::Exists("/system/fonts/emoji/NotoColorEmoji.ttf") ||
                 KAsset::EnsureVfsFile("/system/fonts/emoji/NotoColorEmoji.ttf", "NOTOEMJITTF",
                                       _binary_kurono_notoemoji_start, _binary_kurono_notoemoji_end);
    // the fallback fonts are slices of FALLBK.PAK on the partition
    struct { char magic[4]; uint32_t version, fonts, ranges; } h;
    struct Rec { char name[24]; uint32_t off, len, first, n; } r;
    int made = 0;
    uint64_t size = 0;
    if (!KAsset::Linked(pack(Emoji::PAK_FALLBACK).start, pack(Emoji::PAK_FALLBACK).end) &&
        DiskLog::StatRootFile("FALLBK  PAK", &size) == 0 && read_pack(Emoji::PAK_FALLBACK, 0, &h, sizeof(h)) &&
        h.magic[0] == 'K' && h.version == 1 && h.fonts <= 56) {
        for (uint32_t i = 0; i < h.fonts; i++) {
            if (!read_pack(Emoji::PAK_FALLBACK, sizeof(h) + (uint64_t)i * sizeof(r), &r, sizeof(r))) break;
            r.name[23] = 0;
            if ((uint64_t)r.off + r.len > size) continue;
            char path[80] = "/system/fonts/fallback/";
            int k = 23;
            for (int c = 0; r.name[c] && k < 74; c++) if (r.name[c] != '/') path[k++] = r.name[c];
            for (const char* e = ".ttf"; *e; e++) path[k++] = *e;
            path[k] = 0;
            if (KVFS::Exists(path) || KVFS::WriteRootTarSliceFile(path, "FALLBK  PAK", r.off, r.len) == 0) made++;
        }
    }
    SerialLogger::Log("[emoji] firefox fonts: colour emoji="); SerialLogger::LogDec(emoji ? 1 : 0);
    SerialLogger::Log(" fallback="); SerialLogger::LogDec(made); SerialLogger::Log("\r\n");
}

void Kick() { kick(); }

void Tick() {
    static uint32_t first = 0, seen = 0;
    static bool preloaded = false, repaint = false;
    const uint32_t now = Timer::GetRealMs();
    if (!g_worker && !g_spawn_failed && __atomic_load_n(&g_wanted, __ATOMIC_ACQUIRE)) {
        g_worker = Scheduler::SpawnKernelProcess("emoji", worker_main, PRIO_LOW, 64, 1024);
        if (!g_worker) {
            g_spawn_failed = true;
            SerialLogger::Log("[emoji] worker spawn failed: no emoji\r\n");
        }
    }
    if (!Emoji::Enabled()) return;
    if (!first) {
        first = now ? now : 1;
        Graphics::RequestFrameAt(first + IDLE_AFTER_MS);
    }
    if (!preloaded && now - first >= IDLE_AFTER_MS) {
        preloaded = true;
        Emoji::Preload();
    }
    const bool pending = g_worker && Emoji::Pending();
    if (pending) {
        Scheduler::PokeSleeper(g_worker);
        Graphics::RequestFrameAt(now + 8);
    }
    const uint32_t gen = Emoji::Generation();
    if (gen != seen || pending) {
        if (gen != seen) repaint = true;
        seen = gen;
        Window* w = WindowManager::GetWindows();
        for (int i = 0; i < WM_MAX_WINDOWS; i++)
            if (w[i].state != WIN_CLOSED && w[i].visible) WindowManager::MarkDirty(w[i].id);
        Graphics::MarkUIDirty();
    } else if (repaint) {        // the bars and notices, once everything is in
        repaint = false;
        Graphics::MarkFullScreenDirty();
        Graphics::MarkUIDirty();
    }
}

void Bench() {
    if (!FontTTF::ok) { SerialLogger::Log("[emojibench] no ttf text\r\n"); return; }
    static const char* const name[3] = { "ascii", "symbols", "emoji" };
    static const char* const text[3] = {
        "The quick brown fox jumps over the lazy dog 0123456789, settings and files 42%",
        "Arrows \xe2\x86\x92 \xe2\x86\x90 sum \xe2\x88\x91 root \xe2\x88\x9a euro \xe2\x82\xac box \xe2\x94\xbc greek \xce\xa9 check \xe2\x9c\x93 gear \xe2\x9a\x99",
        "Party \xf0\x9f\x98\x80 \xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd \xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7 \xf0\x9f\x87\xaf\xf0\x9f\x87\xb5 1\xef\xb8\x8f\xe2\x83\xa3 \xe2\x9d\xa4\xef\xb8\x8f \xf0\x9f\x9a\x80 \xe2\x9c\x85 done" };
    const uint64_t per_ms = Timer::TscPerMs();
    if (!per_ms) return;
    auto tsc = []() { uint32_t a, d; __asm__ volatile("lfence; rdtsc" : "=a"(a), "=d"(d)); return ((uint64_t)d << 32) | a; };
    auto ns = [&](uint64_t t, uint32_t n) { return (int)(t * 1000000ull / per_ms / n); };
    for (int i = 0; i < 3; i++) {
        // the first draw loads nothing; what the worker would do is timed on its own
        uint64_t t0 = tsc();
        FontTTF::DrawText(20, 20 + i * 24, 16.0f, text[i], 0xFFFFFFFF);
        const uint64_t cold = tsc() - t0;
        t0 = tsc();
        for (int pass = 0; pass < 4; pass++) {
            while (Emoji::Work()) {}
            FontTTF::DrawText(20, 20 + i * 24, 16.0f, text[i], 0xFFFFFFFF);
        }
        const uint64_t load = tsc() - t0;
        uint64_t draw = 0, meas = 0;
        int w = 0;
        const int N = 2000;
        for (int r = 0; r < N; r++) {
            t0 = tsc();
            FontTTF::DrawText(20, 20 + i * 24, 16.0f, text[i], 0xFFFFFFFF);
            const uint64_t t1 = tsc();
            w = FontTTF::MeasureText(16.0f, text[i]);
            draw += t1 - t0;
            meas += tsc() - t1;
        }
        SerialLogger::Log("[emojibench] "); SerialLogger::Log(name[i]);
        SerialLogger::Log(" first_draw_us="); SerialLogger::LogDec(ns(cold, 1) / 1000);
        SerialLogger::Log(" worker_us="); SerialLogger::LogDec(ns(load, 1) / 1000);
        SerialLogger::Log(" draw_ns="); SerialLogger::LogDec(ns(draw, N));
        SerialLogger::Log(" measure_ns="); SerialLogger::LogDec(ns(meas, N));
        SerialLogger::Log(" width="); SerialLogger::LogDec(w); SerialLogger::Log("\r\n");
    }
}

}  // namespace EmojiKernel
