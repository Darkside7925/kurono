// KLD audio backend. It carries the mixed output of Kurono's AudioServer into the real ALSA PCM of a
// KLD sound container. It mirrors KldNet, see kld_audio.h and the net bridge in kld_net.cpp. The
// container owns the hardware (the sndhda family, with the unmodified snd-hda-intel PCM). When this
// backend is active, Submit() copies each period into a broker owned ring.
#include "kld_audio.h"
#include "pmm.h"              // PhysToVirt for the direct map
#include "kld_broker.h"
#include "../drivers/serial.h"
#include "../drivers/audio_server.h"
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"

extern int LinuxSyscallFutexWakePhys(uint64_t phys_key, int max);

namespace KldAudio {

namespace {

bool      g_wanted = false;
volatile bool g_attached = false;
uint64_t  g_as = 0;
uint64_t  g_ring_phys = 0;
RingHeader* g_hdr = nullptr;
int16_t*  g_slot_base = nullptr;   // first sample byte of slot 0 (kernel view)
Spinlock  g_lock;
uint32_t  g_submitted = 0;
uint32_t  g_period_bytes = 0;

}  // namespace

void SetWanted(bool on) { g_wanted = on; }
bool Wanted() { return g_wanted; }
bool Attached() { return __atomic_load_n(&g_attached, __ATOMIC_ACQUIRE); }

bool InitBackend() {
    // the backend exists so AudioServer::Init can register it; it becomes
    // Ready only once the container's PCM has attached the ring.
    SerialLogger::Log("[kldaud] backend registered (waiting for a sound container)\r\n");
    return true;
}

bool Ready() { return Attached(); }

int64_t Attach(uint64_t address_space, uint64_t ring_phys) {
    if (g_attached) return KldBroker::KLD_EBUSY;
    RingHeader* h = (RingHeader*)PMM::PhysToVirt(ring_phys);
    // the broker zeroed these frames; the kernel initializes the header so the
    // container cannot pick the geometry.
    h->magic      = KLD_AUDIO_MAGIC;
    h->slots      = KLD_AUDIO_SLOTS;
    h->slot_bytes = KLD_AUDIO_SLOT_BYTES;
    h->rate       = 48000;
    h->channels   = 2;
    h->fmt        = 1;             // s16 le (AudioFormat::FMT_S16_LE)
    h->prod = h->cons = h->doorbell = h->drops = h->played = 0;
    g_hdr       = h;
    g_slot_base = (int16_t*)PMM::PhysToVirt(ring_phys + 4096);
    g_ring_phys = ring_phys;
    g_as        = address_space;
    g_submitted = 0;
    g_period_bytes = KLD_AUDIO_SLOT_BYTES;
    __atomic_store_n(&g_attached, true, __ATOMIC_RELEASE);
    SerialLogger::Log("[kldaud] container attached the PCM ring: 48000 Hz s16 stereo, ");
    SerialLogger::LogDec((int)KLD_AUDIO_SLOTS);
    SerialLogger::Log(" periods of ");
    SerialLogger::LogDec((int)KLD_AUDIO_SLOT_BYTES);
    SerialLogger::Log(" bytes\r\n");
    return KldBroker::KLD_OK;
}

void Detach(uint64_t address_space) {
    if (!Attached() || g_as != address_space) return;
    SpinLockGuard g(g_lock);
    __atomic_store_n(&g_attached, false, __ATOMIC_RELEASE);
    g_hdr = nullptr;
    g_slot_base = nullptr;
    SerialLogger::Log("[kldaud] container PCM detached (container gone)\r\n");
}

uint32_t SubmitPeriod(const int16_t* pcm, uint32_t frames) {
    if (!pcm || frames == 0) return 0;
    uint64_t wake = 0;
    // one slot is one mixer period; anything longer is split rather than
    // truncated (the mirror of a backend that queues a period in pieces).
    //
    uint32_t left  = frames;
    const uint8_t* src = (const uint8_t*)pcm;
    {
        SpinLockGuard g(g_lock);
        RingHeader* h = g_hdr;
        if (!h) return 0;
        while (left) {
            uint32_t bytes = left * 4u;   // s16 stereo
            if (bytes > KLD_AUDIO_SLOT_BYTES) bytes = KLD_AUDIO_SLOT_BYTES;
            uint32_t prod = h->prod;
            uint32_t cons = __atomic_load_n(&h->cons, __ATOMIC_ACQUIRE);
            if (prod - cons >= KLD_AUDIO_SLOTS) {
                h->drops++;
                break;   // back-pressure: the mixer keeps the rest queued
            }
            uint32_t slot = prod % KLD_AUDIO_SLOTS;
            uint8_t* dst = (uint8_t*)g_slot_base + (uint64_t)slot * KLD_AUDIO_SLOT_BYTES;
            for (uint32_t i = 0; i < bytes; i++) dst[i] = src[i];
            __atomic_store_n(&h->prod, prod + 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&h->doorbell, 1u, __ATOMIC_RELEASE);
            g_submitted++;
            src  += bytes;
            left -= bytes / 4u;
        }
        wake = g_ring_phys + __builtin_offsetof(RingHeader, doorbell);
    }
    if (left == frames) return 0;   // nothing fit at all: no spurious wake
    LinuxSyscallFutexWakePhys(wake, 1);
    return frames - left;
}

// the ring frame is freed by release_container right after Detach, so every
// reader takes g_lock: reading through a stale pointer here is a fault on a
// frame the broker has already returned to the pool. the counters are read by
// the kldtest runner, i.e. from another kernel process.
uint32_t QueuedFrames() {
    SpinLockGuard g(g_lock);
    RingHeader* h = g_hdr;
    if (!h) return 0;
    uint32_t prod = __atomic_load_n(&h->prod, __ATOMIC_ACQUIRE);
    uint32_t cons = __atomic_load_n(&h->cons, __ATOMIC_ACQUIRE);
    if (prod - cons > KLD_AUDIO_SLOTS) cons = prod;   // resync a lying producer
    return (prod - cons) * (KLD_AUDIO_SLOT_BYTES / 4u);
}

void StopBackend() { /* the ring stays; the container blanks what it holds */ }

void TickBackend() { /* nothing to poll: the container owns the hardware */ }

uint32_t SubmittedPeriods() { return __atomic_load_n(&g_submitted, __ATOMIC_ACQUIRE); }
uint32_t DrainedPeriods() {
    SpinLockGuard g(g_lock);
    RingHeader* h = g_hdr;
    return h ? __atomic_load_n(&h->played, __ATOMIC_ACQUIRE) : 0;
}
uint32_t DroppedPeriods() {
    SpinLockGuard g(g_lock);
    RingHeader* h = g_hdr;
    return h ? __atomic_load_n(&h->drops, __ATOMIC_ACQUIRE) : 0;
}

// the follow process
// The backend is Ready only while a container holds the ring, so the active
// backend has to follow the attach/detach instead of being decided once at
// boot:
//   - nothing is attached at AudioServer::Init time (the container is started
//     later), so Init must not pick kld and leave the machine silent;
//   - when the ring attaches, the mixer switches to it;
//   - when the container goes away (exit, crash, supervisor restart), the
//     mixer falls back to a native backend rather than submitting into a ring
//     nobody drains.
// A 200 ms poll is the same order as the audio pump's own cadence and costs
// one atomic load when nothing changes.
namespace {

bool name_is(const char* a, const char* b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

}  // namespace

[[noreturn]] void FollowEntry()
{
    bool detach_handled = false;
    for (;;) {
        Scheduler::SleepMs(200);
        bool att = Attached();
        const char* active = AudioServer::ActiveBackendName();
        if (att) {
            detach_handled = false;
            // a plugged usb dac still outranks the container (BackendPriority),
            // and an explicit `audio use` is the user's call.
            if (!name_is(active, "kld") && !name_is(active, "usbaudio") &&
                AudioServer::HotplugFollowAllowed()) {
                if (AudioServer::UseBackend("kld")) {
                    SerialLogger::Log("[kldaud] mixer followed the container's PCM\r\n");
                }
            }
            continue;
        }
        if (!name_is(active, "kld") || detach_handled)
            continue;
        detach_handled = true;
        static const char* const fb[] = { "hda", "ac97", "sb16", "pcspk" };
        for (unsigned i = 0; i < sizeof(fb) / sizeof(fb[0]); i++)
            if (AudioServer::UseBackend(fb[i])) break;
        SerialLogger::Log("[kldaud] container PCM gone, mixer fell back to ");
        SerialLogger::Log(AudioServer::ActiveBackendName());
        SerialLogger::Log("\r\n");
    }
}

}  // namespace KldAudio

// end of file.
