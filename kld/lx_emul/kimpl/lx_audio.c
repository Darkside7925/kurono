// lx_emul: the container side of the KLD audio bridge. Kurono's AudioServer mixes every stream. When
// it runs the "kld" backend, its Submit() copies each period into a broker-owned ring
// (src/kernel/kld_audio.cpp) and futex-wakes a doorbell.

#include <linux/kernel.h>
#include <sound/core.h>
#include <sound/pcm.h>

#include "lx_kshim.h"
#include "lx_broker.h"

// userspace-context OS glue (lx_os.c / lx_sched.c).
void *lx_os_reserve(unsigned long bytes);
void  lx_os_unreserve(void *p, unsigned long bytes);
int   lx_os_futex_wait(volatile unsigned int *addr, unsigned int val, long long timeout_ns);
struct lx_task *lx_task_spawn(const char *name, int (*fn)(void *), void *arg);

// frames in one ring slot (s16 stereo, so bytes/4). matches AudioMixer's
// PERIOD_FRAMES on the kernel side.
#define LX_AUDIO_SLOT_FRAMES (LX_AUDIO_SLOT_BYTES / 4u)

static struct lx_audio_ring *g_ring;
static struct snd_pcm_substream *g_sub;
static volatile int g_stop;
static unsigned int g_drained;      // periods pushed into the PCM (heartbeat)
static unsigned int g_drops_seen;   // periods lost to an underrun
static int g_started;               // the server has submitted at least one period

// block until the doorbell moves or sleep for `ms`. a timeout means nothing
// arrived; hand the slice to the cooperative kernel processes.
static void ring_wait(int ms)
{
    unsigned int seen = g_ring->doorbell;
    if (lx_os_futex_wait(&g_ring->doorbell, seen, (long long)ms * 1000000ll) == 1)
        lx_os_idle_ms(0);
}

// (re)start the substream after a prepare, or when it is still PREPARED (the
// bridge deliberately does not pre-fill, so the first period must start it).
// -EBADFD is a stream that is already RUNNING, which is not an error.
static int pcm_ensure_running(void)
{
    struct snd_pcm_runtime *run = g_sub->runtime;
    if (!run) return -1;
    if (run->state == SNDRV_PCM_STATE_RUNNING)
        return 0;
    int rc = snd_pcm_kernel_ioctl(g_sub, SNDRV_PCM_IOCTL_START, NULL);
    return rc < 0 && rc != -EBADFD ? rc : 0;
}

// write `frames` of s16 stereo from `src` into the substream. snd_pcm_kernel_write
// blocks until the hardware pulls it, which is exactly the back-pressure the
// ring's `cons` index then reports.
static int push_period(const void *src, unsigned int frames)
{
    unsigned int want = frames;
    const char *p = (const char *)src;
    if (pcm_ensure_running() < 0)
        return -1;
    while (want) {
        snd_pcm_sframes_t n = snd_pcm_kernel_write(g_sub, p, want);
        if (n == -EPIPE) {
            // underrun: the container was too slow to fill the PCM. the core is
            // now XRUN; re-prepare so the stream keeps playing instead of
            // stopping for good. a real alsa client does the same.
            snd_pcm_kernel_ioctl(g_sub, SNDRV_PCM_IOCTL_PREPARE, NULL);
            return -1;
        }
        if (n < 0)
            return -1;
        if (n == 0) {
            ring_wait(1);
            continue;
        }
        p += (size_t)n * 4u;   // s16 stereo
        want -= (unsigned int)n;
        g_drained++;
    }
    return 0;
}

// one period of silence, so the PCM keeps running when the app stops. only after
// the server has submitted (a boot that plays nothing leaves the PCM in PREPARED
// instead of starting it on silence) and only after a few quiet ticks, so a
// normal gap between periods never adds a pop.
static void push_silence(void)
{
    static int16_t zeros[LX_AUDIO_SLOT_FRAMES * 2u];   // frames * stereo channels
    push_period(zeros, LX_AUDIO_SLOT_FRAMES);
}

static int drain_thread(void *arg)
{
    (void)arg;
    int silence = 0;
    while (!g_stop) {
        unsigned int cons = g_ring->cons;
        unsigned int prod = g_ring->prod;
        if (cons == prod) {
            if (!g_started || ++silence < 3) {
                ring_wait(10);
                continue;
            }
            push_silence();
            silence = 0;
            ring_wait(10);
            continue;
        }
        silence = 0;
        g_started = 1;
        unsigned int slot = cons % LX_AUDIO_SLOTS;
        const int16_t *src = (const int16_t *)((const char *)g_ring + 4096
                                               + (size_t)slot * LX_AUDIO_SLOT_BYTES);
        int rc = push_period(src, LX_AUDIO_SLOT_FRAMES);
        // the period left the ring either way: on an underrun the PCM was
        // re-prepared and this slot is lost (a real alsa client drops it too).
        // only a clean write counts as played, so the counters cannot claim
        // audio that never reached the codec.
        __atomic_store_n(&g_ring->cons, cons + 1, __ATOMIC_RELEASE);
        if (rc == 0)
            __atomic_fetch_add(&g_ring->played, 1u, __ATOMIC_RELEASE);
        else
            g_drops_seen++;
        // bookkeeping only; the kernel reads `cons` for its queued-frame math.
        lx_broker_call(LX_KLD_OP_AUDIO_KICK, rc == 0 ? 1u : 0u, 0, 0, 0);
    }
    return 0;
}

// attach the shared PCM ring and start draining it into `sub`. `sub` must be
// prepared (hw+sw params done) and must NOT be pre-filled: in bridge mode the
// only source of samples is Kurono's mixer, so a boot that plays nothing leaves
// the PCM in PREPARED rather than starting it on the container's own tone.
// returns 0 attached, <0 the broker refused this boot / no ring.
int lx_audio_bridge_start(struct snd_pcm_substream *sub)
{
    if (!sub) return -1;
    unsigned long bytes = (unsigned long)LX_AUDIO_PAGES * 4096ul;
    void *va = lx_os_reserve(bytes);
    if (!va) {
        lx_log("[lx_audio] ring reserve failed\n");
        return -1;
    }
    long r = lx_broker_call(LX_KLD_OP_AUDIO_ATTACH, (unsigned long)va, 0, 0, 0);
    if (r < 0) {
        // not a kurono.kld.audio=1 / kldtest=sndhda boot: the caller falls back
        // to the family's own tone test. quiet, this is the normal case.
        lx_os_unreserve(va, bytes);
        return (int)r;
    }
    struct lx_audio_ring *ring = (struct lx_audio_ring *)va;
    g_sub = sub;
    g_ring = ring;
    g_stop = 0;
    g_drained = 0;
    g_started = 0;
    if (ring->magic != LX_AUDIO_MAGIC) {
        lx_log("[lx_audio] WARNING: ring magic mismatch\n");
        return -1;
    }
    lx_task_spawn("lx-audiod", drain_thread, NULL);
    lx_log("[lx_audio] container PCM attached as Kurono's audio backend\n");
    return 0;
}

unsigned int lx_audio_drained(void)   { return g_drained; }
unsigned int lx_audio_played(void)    { return g_ring ? g_ring->played : 0; }
unsigned int lx_audio_submitted(void) { return g_ring ? g_ring->prod : 0; }
unsigned int lx_audio_drops(void)     { return g_ring ? g_ring->drops : 0; }

// end of file.
