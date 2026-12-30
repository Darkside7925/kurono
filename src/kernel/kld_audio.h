#pragma once
// the KLD audio backend makes the ALSA PCM of a KLD sound container the backend of Kurono's own
// AudioServer. The container owns the hardware, an unmodified snd-hda-intel PCM, proved by the sndhda
// family. The audio server mixes every stream as it does for the native HDA and SB16 backends.

#include "types.h"

namespace KldAudio {

// The shared ring geometry. Keep in lockstep with
// kld/lx_emul/kimpl/lx_broker.h (LX_AUDIO_*). One header page + the sample
// slot area; s16 stereo @ 48 kHz, so one period of AudioMixer::PERIOD_FRAMES
// (1024) is 4 KiB. 64 slots = ~1.4 s of audio of slack.
constexpr uint32_t KLD_AUDIO_MAGIC      = 0x4B4C4131u;  // "KLA1"
constexpr uint32_t KLD_AUDIO_SLOTS      = 64;
constexpr uint32_t KLD_AUDIO_SLOT_BYTES = 4096;         // one 1024-frame period
constexpr uint32_t KLD_AUDIO_PAGES      = 1 + KLD_AUDIO_SLOTS * KLD_AUDIO_SLOT_BYTES / 4096;

struct RingHeader {
    uint32_t magic;
    uint32_t slots, slot_bytes;
    uint32_t rate, channels, fmt;   // the period format (s16le stereo, the mixer's)
    volatile uint32_t prod;         // kernel writes
    volatile uint32_t cons;         // container writes
    volatile uint32_t doorbell;     // futex word the container's drain thread waits on
    volatile uint32_t drops;        // kernel: ring full
    volatile uint32_t played;       // container: slots drained into its PCM
    uint32_t pad;
};

// set from the boot cmdline before AudioServer::Init probes backends: only then
// does this backend register itself, and only for a sound container.
void SetWanted(bool on);
bool Wanted();

// broker grant (/release) of the shared ring for one container.
int64_t    Attach(uint64_t address_space, uint64_t ring_phys);
void       Detach(uint64_t address_space);
bool       Attached();

// the AudioBackend half calls these (namespace scope so audio_backend_kld.cpp
// keeps no broker state of its own).
bool     InitBackend();
bool     Ready();
uint32_t SubmitPeriod(const int16_t* pcm, uint32_t frames);
uint32_t QueuedFrames();
void     StopBackend();
void     TickBackend();

// follow process (a kernel process, spawned only on a flagged boot): the kld
// backend is Ready only while a container holds the ring, so this makes the
// mixer follow the container - switch to it when the PCM attaches, fall back to
// a native backend when it goes away - instead of claiming at boot a backend
// whose hardware does not exist yet (and leaving the machine silent when the
// container never starts).
[[noreturn]] void FollowEntry();

// diagnostics: periods the mixer submitted into the ring, and periods the
// container reports it drained into its PCM (the ring header's counters, so
// this is what actually crossed the boundary, not an estimate).
uint32_t SubmittedPeriods();
uint32_t DrainedPeriods();
uint32_t DroppedPeriods();

}  // namespace KldAudio

// end of file.
