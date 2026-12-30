//  kurono os - KLD sound-container audio backend
//
//  Makes a Linux ALSA PCM running in a KLD container the backend of Kurono's
//  own AudioServer (the audio mirror of the KLD eth0 bridge). Behind
//  kurono.kld.audio=1, default off: without it the native backends are probed
//  exactly as before. The container must be the sndhda family (its unmodified
//  snd-hda-intel PCM); the broker ring this submits into is drained by the
//  container into that PCM. See src/kernel/kld_audio.{h,cpp}.
#include "audio_backend.h"
#include "audio_mixer.h"
#include "serial.h"
#include "../kernel/types.h"
#include "../kernel/kld_audio.h"

namespace {

class KldAudioBackend final : public AudioBackend {
public:
    const char* Name() const override { return "kld"; }

    bool Init() override {
        // only a boot that asked for the KLD audio path registers us; the
        // container's PCM attaches the ring later (the kld-auto process starts
        // it after this probe). Init is the "may be used" answer, IsReady() is
        // the "the container is attached" one, so AudioServer::Init does not
        // select a backend that has no hardware until the ring exists; the
        // follow process then switches the mixer over.
        if (ready_) return true;
        if (!KldAudio::Wanted()) return false;
        if (!KldAudio::InitBackend()) return false;
        ready_ = true;
        return true;
    }

    // the ring exists only while a container holds it.
    bool IsReady() const override { return ready_ && KldAudio::Attached(); }

    uint32_t Submit(const int16_t* pcm, uint32_t frames) override {
        if (!ready_ || !pcm) return 0;
        if (!KldAudio::Ready()) return 0;   // container not attached yet: retry
        return KldAudio::SubmitPeriod(pcm, frames);
    }

    uint32_t QueuedFrames() const override {
        return KldAudio::QueuedFrames();
    }

    uint32_t SampleRate() const override { return AudioMixer::INTERNAL_RATE; }

    void Stop() override { KldAudio::StopBackend(); ready_ = false; }

    void SetMasterVolume(int v) override { master_vol_ = v; /* the container's codec keeps its own */ }
    int  GetMasterVolume() const override { return master_vol_; }

    void Tick() override { KldAudio::TickBackend(); }

private:
    bool ready_      = false;
    int  master_vol_ = 80;
};

static KldAudioBackend g_kld;

struct __register_kld {
    __register_kld() { AudioServer::RegisterBackend(&g_kld); }
};
static __register_kld _reg_kld_;

} // namespace
