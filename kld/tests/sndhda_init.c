// sndhda family init order: the unmodified ALSA core, the hd-audio bus/core,
// the codec drivers, then the snd-hda-intel PCI driver.
//
// The container has no initcall sections for module_init, so each module's
// module_init alias is called by name in the order a real kernel's initcall
// levels would run them:
//   subsys_initcall alsa_sound_init (sound/core/sound.c)   - lx_corelib_init
//   subsys_initcall hda_bus_init     (sound/hda/hda_bus_type.c) - lx_corelib_init
//   module_init     alsa_pcm_init    (sound/core/pcm.c)
//   module_init     generic_driver   (sound/pci/hda/hda_generic.c)
//   module_init     realtek_driver   (sound/pci/hda/patch_realtek.c)
//   module_init     hdmi_driver      (sound/pci/hda/patch_hdmi.c)
//   module_init     azx_driver       (sound/pci/hda/hda_intel.c)  registers the
//                                    pci driver; the probe runs afterwards
// QEMU's codec is a Red Hat "generic" id, so the generic parser binds it; the
// realtek driver is the one that binds an ALC2xx/3xx codec on real hardware
// (my laptop) and is registered here so that path is present.
//
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <sound/core.h>
#include <sound/control.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/hda_codec.h>

#include "kimpl/lx_kshim.h"

extern const struct bus_type snd_hda_bus_type;

// diagnostics: what the codec probe actually found (logged once at 2 s and
// again on failure, so a boot log says why there is no PCM).
static void dump_one_codec(struct device *dev, void *data)
{
    (void)data;
    struct hdac_device *hdev = dev_to_hdac_dev(dev);
    struct hda_codec *codec = container_of(hdev, struct hda_codec, core);
    struct hda_pcm *cpcm;
    int n = 0;

    lx_log("[kld-sndhda] codec ");
    lx_log_line(dev_name(dev));
    lx_log("[kld-sndhda]   vendor=");
    lx_log_hex(hdev->vendor_id);
    lx_log(" subsys=");
    lx_log_hex(hdev->subsystem_id);
    lx_log(" rev=");
    lx_log_hex(hdev->revision_id);
    lx_log(" afg=");
    lx_log_hex(hdev->afg);
    lx_log(" mfg=");
    lx_log_hex(hdev->mfg);
    lx_log(" cfg=");
    lx_log_u((unsigned long)codec->configured);
    lx_log("\n");
    lx_log("[kld-sndhda]   chip=");
    lx_log_line(hdev->chip_name ? hdev->chip_name : "?");
    lx_log("[kld-sndhda]   preset=");
    lx_log_line(codec->preset && codec->preset->name ? codec->preset->name : "none");
    list_for_each_entry(cpcm, &codec->pcm_list_head, list) {
        n++;
        lx_log("[kld-sndhda]   pcm ");
        lx_log_line(cpcm->name ? cpcm->name : "?");
        lx_log("[kld-sndhda]     out_sub=");
        lx_log_u(cpcm->stream[SNDRV_PCM_STREAM_PLAYBACK].substreams);
        lx_log(" in_sub=");
        lx_log_u(cpcm->stream[SNDRV_PCM_STREAM_CAPTURE].substreams);
        lx_log(" type=");
        lx_log_u(cpcm->pcm_type);
        lx_log(" dev=");
        lx_log_u((unsigned long)cpcm->device);
        lx_log("\n");
    }
    lx_log("[kld-sndhda]   pcms=");
    lx_log_u((unsigned long)n);
    lx_log("\n");
}

static void dump_codecs(void)
{
    bus_for_each_dev(&snd_hda_bus_type, NULL, NULL, dump_one_codec);
}

// how many codec drivers are registered on the hda bus. the per-driver names
// are all this container's KBUILD_MODNAME ("sndhda"), so only the count is
// meaningful - the rc of each codec init above is what shows realtek's driver
// registered.
static int count_one_driver(struct device_driver *drv, void *data)
{
    (void)drv;
    (*(int*)data)++;
    return 0;
}

static void dump_codec_drivers(void)
{
    int n = 0;
    bus_for_each_drv(&snd_hda_bus_type, NULL, &n, count_one_driver);
    lx_log("[kld-sndhda] codec drivers registered=");
    lx_log_u((unsigned long)n);
    lx_log("\n");
}

// a kernel client has no alsa-lib mixer to run: the codec's amps come up at
// whatever the card's controls initialise to, and QEMU's codec is silent until
// the playback path is unmuted and given gain. set every MIXER "Playback"
// integer control to its maximum and every playback switch on, exactly the
// writes `amixer -c0 sset Master unmute 100%` makes. returns how many changed.
//
// input-side "Playback" controls are excluded: a real ALC codec exposes "Mic
// Playback Volume/Switch" (mic looped to the output) and "Beep Playback", and
// a blanket unmute at 100% would turn a laptop into a microphone monitor.
//
static bool is_input_playback(const char* name)
{
    return strstr(name, "Mic") || strstr(name, "Capture") ||
           strstr(name, "Beep") || strstr(name, "Loopback");
}

static int unmute_playback(struct snd_card *card)
{
    struct snd_kcontrol *kctl;
    struct snd_ctl_elem_value *uval;
    struct snd_ctl_elem_info *uinfo;
    int changed = 0;

    uval = kzalloc(sizeof(*uval), GFP_KERNEL);
    uinfo = kzalloc(sizeof(*uinfo), GFP_KERNEL);
    if (!uval || !uinfo) {
        kfree(uval);
        kfree(uinfo);
        return 0;
    }
    down_read(&card->controls_rwsem);
    list_for_each_entry(kctl, &card->controls, list) {
        unsigned int i;

        if (kctl->id.iface != SNDRV_CTL_ELEM_IFACE_MIXER)
            continue;
        if (!strstr(kctl->id.name, "Playback"))
            continue;
        if (is_input_playback(kctl->id.name))
            continue;
        memset(uinfo, 0, sizeof(*uinfo));
        uinfo->id = kctl->id;
        if (kctl->info(kctl, uinfo) < 0)
            continue;
        memset(uval, 0, sizeof(*uval));
        uval->id = kctl->id;
        if (uinfo->type == SNDRV_CTL_ELEM_TYPE_BOOLEAN) {
            for (i = 0; i < uinfo->count; i++)
                uval->value.integer.value[i] = 1;
        } else if (uinfo->type == SNDRV_CTL_ELEM_TYPE_INTEGER) {
            for (i = 0; i < uinfo->count; i++)
                uval->value.integer.value[i] = uinfo->value.integer.max;
        } else {
            continue;
        }
        if (kctl->put(kctl, uval) > 0) {
            changed++;
            lx_log("[kld-sndhda]   unmute ");
            lx_log_line(kctl->id.name);
        }
    }
    up_read(&card->controls_rwsem);
    kfree(uval);
    kfree(uinfo);
    return changed;
}

extern int kld_init_pcm(void);
extern int kld_init_hda_generic(void);
extern int kld_init_patch_realtek(void);
extern int kld_init_patch_hdmi(void);
extern int kld_init_hda_intel(void);
// userspace-half handshake (lx_emul/lx_emul.c): writes /tmp/sndhda.result.
extern void lx_result(const char *s);

static int run_one(const char *name, int (*fn)(void))
{
    lx_log("[kld-sndhda] init ");
    lx_log(name);
    lx_log(" -> ");
    int rc = fn ? fn() : -1;
    if (rc < 0) { lx_log("-"); lx_log_u((unsigned long)(-rc)); }
    else        { lx_log_u((unsigned long)rc); }
    lx_log("\n");
    return rc;
}

int kld_family_init(void)
{
    int rc;
    rc = run_one("snd-pcm", kld_init_pcm);
    if (rc < 0)
        return rc;
    // all codec drivers must be registered before the controller probe asks the
    // hda bus to configure a codec.
    lx_pci_defer_probe(true);
    rc = run_one("snd-hda-codec-generic", kld_init_hda_generic);
    if (rc < 0)
        return rc;
    rc = run_one("snd-hda-codec-realtek", kld_init_patch_realtek);
    if (rc < 0)
        return rc;
    rc = run_one("snd-hda-codec-hdmi", kld_init_patch_hdmi);
    if (rc < 0)
        return rc;
    dump_codec_drivers();
    rc = run_one("snd-hda-intel", kld_init_hda_intel);
    if (rc < 0)
        return rc;
    lx_pci_probe_deferred();
    return 0;
}

// the tone
// after the probe bound, the card and its PCM device exist. drive them the way
// an in-kernel client (OSS emulation, USB gadget) does: open the substream,
// choose hw params, prepare, write one buffer of a 440 Hz sine in kernel mode,
// start. the HDA controller's cyclic BDL repeats the buffer, so qemu's hda
// codec converts it to the -audiodev wav.

// snd_cards is private to sound/core; snd_card_ref() is the public way to walk
// them by index.
static struct snd_pcm *find_pcm(struct snd_card **card_out)
{
    for (int i = 0; i < SNDRV_CARDS; i++) {
        struct snd_card *card = snd_card_ref(i);
        if (!card)
            continue;
        struct snd_device *dev;
        list_for_each_entry(dev, &card->devices, list) {
            if (dev->type == SNDRV_DEV_PCM) {
                *card_out = card;
                return (struct snd_pcm *)dev->device_data;
            }
        }
        snd_card_unref(card);
    }
    *card_out = NULL;
    return NULL;
}

// reduce an interval to one value (upstream pcm_oss.c's snd_interval_refine_set
// sets the same fields).
static void set_interval(struct snd_interval *i, unsigned int val)
{
    i->min = i->max = val;
    i->openmin = i->openmax = 0;
    i->empty = 0;
    i->integer = 1;
}

// the one configuration the tone uses, chosen in snd_pcm_hw_params_choose's
// order: access, format, subformat, channels, rate. leaving a mask at one bit
// makes hw_params_choose keep it (it refines toward the current min).
static void choose_params(struct snd_pcm_hw_params *p)
{
    _snd_pcm_hw_params_any(p);
    snd_mask_leave(hw_param_mask(p, SNDRV_PCM_HW_PARAM_ACCESS),
                   (__force unsigned int)SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    snd_mask_leave(hw_param_mask(p, SNDRV_PCM_HW_PARAM_FORMAT),
                   (__force unsigned int)SNDRV_PCM_FORMAT_S16_LE);
    snd_mask_leave(hw_param_mask(p, SNDRV_PCM_HW_PARAM_SUBFORMAT),
                   (__force unsigned int)SNDRV_PCM_SUBFORMAT_STD);
    set_interval(hw_param_interval(p, SNDRV_PCM_HW_PARAM_CHANNELS), 2);
    set_interval(hw_param_interval(p, SNDRV_PCM_HW_PARAM_RATE), 48000);
    // the controller's BDL loops over the whole ALSA buffer, and hw_params_choose otherwise takes the
    // minimum (1024 frames, one 21 ms period). The DMA then wraps at every period, so a continuous
    // writer (the bridge) has to win a race at each wrap, or a moment of stale samples is replayed.
    // That was measured as a ~1.4 ms dropout every 21 ms, audible as roughness.
    set_interval(hw_param_interval(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE), 1024);
    set_interval(hw_param_interval(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE), 8192);
    p->cmask = p->rmask = ~0U;
}

static void fill_tone(void *buf, unsigned int frames, unsigned int rate,
                      unsigned int channels, unsigned int hz)
{
    int16_t *p = (int16_t *)buf;
    uint32_t phase = 0;
    uint32_t inc = (uint32_t)(((uint64_t)hz << 16) / rate);
    for (unsigned int f = 0; f < frames; f++) {
        int32_t x = (int32_t)(phase & 0x7FFF);
        int32_t y = (x * (32768 - x)) >> 13;
        if (phase & 0x8000) y = -y;
        int16_t s = (int16_t)(y * 3 / 4);
        for (unsigned int c = 0; c < channels; c++)
            *p++ = s;
        phase = (phase + inc) & 0xFFFF;
    }
}

void kld_family_after_probe(void)
{
    // azx_probe() only registers the pci driver binding: the real bring-up
    // (azx_first_init, the codec probe, snd_card_register) runs in
    // azx_probe_continue() on the system workqueue, scheduled by probe(). it
    // runs on its own thread while this one sleeps, so wait for the card to
    // appear instead of reading it too early.
    struct snd_card *card = NULL;
    struct snd_pcm *pcm = NULL;
    for (int i = 0; i < 300 && !pcm; i++) {
        pcm = find_pcm(&card);
        if (!pcm) {
            // after 2 s the probe has surely run; dump what it built once.
            if (i == 20)
                dump_codecs();
            msleep(100);
        }
    }
    if (!pcm) {
        lx_log("[kld-sndhda] no pcm device on any card after 30 s\n");
        dump_codecs();
        lx_result("FAIL no pcm device");
        return;
    }
    lx_log("[kld-sndhda] card '");
    lx_log(card->id);
    lx_log("' pcm found\n");
    int unmuted = unmute_playback(card);
    lx_log("[kld-sndhda] unmuted playback ctls=");
    lx_log_u((unsigned long)unmuted);
    lx_log("\n");

    struct file whole_file;
    memset(&whole_file, 0, sizeof(whole_file));
    struct snd_pcm_substream *sub = NULL;
    int err = snd_pcm_open_substream(pcm, SNDRV_PCM_STREAM_PLAYBACK,
                                     &whole_file, &sub);
    if (err < 0 || !sub) {
        lx_log("[kld-sndhda] open_substream failed\n");
        lx_result("FAIL open_substream");
        return;
    }

    struct snd_pcm_hw_params params;
    choose_params(&params);
    err = snd_pcm_kernel_ioctl(sub, SNDRV_PCM_IOCTL_HW_PARAMS, &params);
    if (err < 0) {
        lx_log("[kld-sndhda] hw_params failed\n");
        lx_result("FAIL hw_params");
        snd_pcm_release_substream(sub);
        return;
    }
    // the default stop_threshold is buffer_size, so the core stops the stream
    // the first time the ring empties. the hda controller loops the BDL in
    // hardware, so keep it running with stop_threshold at the maximum: the one
    // buffer of tone repeats for as long as we let it.
    struct snd_pcm_sw_params sw;
    memset(&sw, 0, sizeof(sw));
    sw.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    sw.period_step = 1;
    sw.avail_min = 1;
    sw.start_threshold = 1;
    sw.stop_threshold = ~(snd_pcm_uframes_t)0;
    sw.silence_threshold = 0;
    sw.silence_size = 0;
    sw.proto = SNDRV_PROTOCOL_VERSION(2, 0, 0);
    err = snd_pcm_kernel_ioctl(sub, SNDRV_PCM_IOCTL_SW_PARAMS, &sw);
    if (err < 0) {
        lx_log("[kld-sndhda] sw_params failed\n");
        lx_result("FAIL sw_params");
        snd_pcm_release_substream(sub);
        return;
    }
    err = snd_pcm_kernel_ioctl(sub, SNDRV_PCM_IOCTL_PREPARE, NULL);
    if (err < 0) {
        lx_log("[kld-sndhda] prepare failed\n");
        lx_result("FAIL prepare");
        snd_pcm_release_substream(sub);
        return;
    }

    struct snd_pcm_runtime *run = sub->runtime;
    unsigned int frames = (unsigned int)run->buffer_size;
    unsigned int rate = run->rate;
    unsigned int channels = run->channels;
    lx_log("[kld-sndhda] prepared state=");
    lx_log_u((unsigned long)run->state);
    lx_log(" buf=");
    lx_log_u(frames);
    lx_log(" rate=");
    lx_log_u(rate);
    lx_log(" ch=");
    lx_log_u(channels);
    lx_log("\n");

    // with kurono.kld.audio=1 this PCM is the sink of Kurono's AudioServer rather than the family's
    // own tone. The broker only grants the ring on that boot, so an ungranted attach is the normal
    // path: fall through and play the tone. In bridge mode nothing is written from here.
    extern int lx_audio_bridge_start(struct snd_pcm_substream *);
    extern unsigned int lx_audio_drained(void);
    extern unsigned int lx_audio_played(void);
    extern unsigned int lx_audio_submitted(void);
    extern unsigned int lx_audio_drops(void);
    if (lx_audio_bridge_start(sub) == 0) {
        lx_log("[kld-sndhda] audio bridge attached\n");
        // the kernel's kldtest runner drives a tone through AudioServer once we
        // are attached and then reads this thread's counters. wait long enough
        // for that handshake (the mixer pumps in its own process), then write
        // what actually crossed the boundary.
        for (int i = 0; i < 400; i++) {
            msleep(100);
            if (lx_audio_drained() >= 8)
                break;
        }
        char bres[128];
        unsigned int sub_n = lx_audio_submitted(), played = lx_audio_played(),
                     drained = lx_audio_drained();
        // PASS needs the periods the server submitted to have arrived and been
        // written to the real PCM: a ring that never moved proves nothing.
        //
        scnprintf(bres, sizeof(bres),
                  "%s rate=%u frames=%u submitted=%u played=%u drained=%u drops=%u",
                  (played >= 1 && drained >= 1) ? "PASS BRIDGE" : "FAIL BRIDGE no periods crossed",
                  rate, frames, sub_n, played, drained, lx_audio_drops());
        lx_log("[kld-sndhda] ");
        lx_log(bres);
        lx_log("\n");
        lx_result(bres);
        return;   // leave the substream live: it is the server's output
    }

    size_t bytes = (size_t)frames * channels * 2;
    void *buf = kmalloc(bytes, GFP_KERNEL);
    if (!buf) {
        lx_result("FAIL no tone buffer");
        snd_pcm_release_substream(sub);
        return;
    }
    fill_tone(buf, frames, rate, channels, 440);
    // what snd_pcm_lib_write() does in kernel mode: interleaved, whole buffer
    // at once so the cyclic BDL starts full.
    snd_pcm_sframes_t wrote = snd_pcm_kernel_write(sub, buf, frames);
    kfree(buf);
    lx_log("[kld-sndhda] wrote=");
    lx_log_u((unsigned long)wrote);
    lx_log(" state=");
    lx_log_u((unsigned long)run->state);
    lx_log(" appl=");
    lx_log_u((unsigned long)run->control->appl_ptr);
    lx_log(" hw=");
    lx_log_u((unsigned long)run->status->hw_ptr);
    lx_log("\n");
    if (wrote < (snd_pcm_sframes_t)frames) {
        lx_log("[kld-sndhda] pcm write short\n");
        lx_result("FAIL pcm write short");
        snd_pcm_release_substream(sub);
        return;
    }

    // a plain write that fills the buffer crosses the default start threshold,
    // so snd_pcm_lib_write() has already started the stream (state RUNNING).
    // only an explicitly still-PREPARED stream needs the START ioctl; asking
    // START on a RUNNING stream is -EBADFD, which is not a failure here.
    if (run->state == SNDRV_PCM_STATE_PREPARED) {
        err = snd_pcm_kernel_ioctl(sub, SNDRV_PCM_IOCTL_START, NULL);
        if (err < 0) {
            lx_log("[kld-sndhda] start failed err=-");
            lx_log_u((unsigned long)(-err));
            lx_log(" state=");
            lx_log_u((unsigned long)run->state);
            lx_log("\n");
            lx_result("FAIL start");
            snd_pcm_release_substream(sub);
            return;
        }
    } else if (run->state != SNDRV_PCM_STATE_RUNNING) {
        lx_log("[kld-sndhda] not prepared/running after write\n");
        lx_result("FAIL unexpected pcm state");
        snd_pcm_release_substream(sub);
        return;
    }
    lx_log("[kld-sndhda] tone playing\n");
    // leave the substream running: the controller's cyclic BDL keeps repeating
    // the buffer, so qemu's -audiodev wav keeps receiving the tone while the
    // container serves. the host-side regression script is what proves the wav
    // is non-silent and ~440 Hz.
    unsigned int fmt = (unsigned int)run->format;
    unsigned int periods = run->periods;

    msleep(2000);

    char res[96];
    scnprintf(res, sizeof(res), "PASS rate=%u fmt=%u frames=%u periods=%u",
              rate, fmt, frames, periods);
    lx_log("[kld-sndhda] ");
    lx_log(res);
    lx_log("\n");
    lx_result(res);
}
