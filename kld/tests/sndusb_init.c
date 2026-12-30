// sndusb family: the unmodified USB Audio Class driver (sound/usb) on the usb
// core + xhci hcd the usbxhci family proves, behind QEMU's -device usb-audio.
//
// Init order (a real kernel's initcall order):
//   subsys_initcall usb_init   (drivers/usb/core/usb.c)  - the bus + hub driver
//   module_init     alsa_pcm_init / rawmidi / hwdep      - the ALSA cores the
//                                                        class driver selects
//   module_init     snd_usb_audio_init (sound/usb/card.c)- registers the
//                                                        usb_interface driver
//   module_init     xhci_pci_init                        - probe; the hub then
//                                                        enumerates the device
//                                                        and snd-usb-audio binds
// the class driver's probe runs in the hub workqueue, so after_probe polls for
// the sound card instead of reading it right away.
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

#include "kimpl/lx_kshim.h"

extern int kld_init_usb(void);        // drivers/usb/core/usb.c
extern int kld_init_pcm(void);        // sound/core/pcm.c
extern int kld_init_rawmidi(void);    // sound/core/rawmidi.c
extern int kld_init_hwdep(void);      // sound/core/hwdep.c
extern int kld_init_card(void);       // sound/usb/card.c (snd-usb-audio)
extern int kld_init_xhci_pci(void);   // drivers/usb/host/xhci-pci.c
// userspace-half handshake (lx_emul/lx_emul.c): writes /tmp/sndusb.result.
extern void lx_result(const char *s);

static int run_one(const char *name, int (*fn)(void))
{
    lx_log("[kld-sndusb] init ");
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
    rc = run_one("snd-rawmidi", kld_init_rawmidi);
    if (rc < 0)
        return rc;
    rc = run_one("snd-hwdep", kld_init_hwdep);
    if (rc < 0)
        return rc;
    rc = run_one("usb-core", kld_init_usb);
    if (rc < 0)
        return rc;
    // the interface driver must be registered before the hub enumerates the
    // device, exactly like the usbxhci family's usbhid.
    rc = run_one("snd-usb-audio", kld_init_card);
    if (rc < 0)
        return rc;
    rc = run_one("xhci-pci", kld_init_xhci_pci);
    if (rc < 0)
        return rc;
    return 0;
}

// the PCM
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

static void dump_pcms(struct snd_card *card)
{
    struct snd_device *dev;
    list_for_each_entry(dev, &card->devices, list) {
        if (dev->type != SNDRV_DEV_PCM)
            continue;
        struct snd_pcm *pcm = (struct snd_pcm *)dev->device_data;
        lx_log("[kld-sndusb] pcm ");
        lx_log_line(pcm->name ? pcm->name : "?");
        lx_log("[kld-sndusb]   out=");
        lx_log_u((unsigned long)pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream_count);
        lx_log(" in=");
        lx_log_u((unsigned long)pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream_count);
        lx_log("\n");
    }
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

// the tone configuration, in hw_params_choose's order. `strict` pins 48 kHz /
// 1024-frame periods / 8192-frame buffer (the sndhda choice); the class device
// may not offer that exact set, so a failed attempt is retried without those
// constraints and the driver's own choice is used.
static void choose_params(struct snd_pcm_hw_params *p, int strict)
{
    _snd_pcm_hw_params_any(p);
    snd_mask_leave(hw_param_mask(p, SNDRV_PCM_HW_PARAM_ACCESS),
                   (__force unsigned int)SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    snd_mask_leave(hw_param_mask(p, SNDRV_PCM_HW_PARAM_FORMAT),
                   (__force unsigned int)SNDRV_PCM_FORMAT_S16_LE);
    snd_mask_leave(hw_param_mask(p, SNDRV_PCM_HW_PARAM_SUBFORMAT),
                   (__force unsigned int)SNDRV_PCM_SUBFORMAT_STD);
    set_interval(hw_param_interval(p, SNDRV_PCM_HW_PARAM_CHANNELS), 2);
    if (strict) {
        set_interval(hw_param_interval(p, SNDRV_PCM_HW_PARAM_RATE), 48000);
        set_interval(hw_param_interval(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE), 1024);
        set_interval(hw_param_interval(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE), 8192);
    }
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

// a kernel client has no alsa-lib mixer: unmute every playback mixer control.
// QEMU's usb-audio card exposes "PCM Playback Switch"/"PCM Playback Volume".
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
            lx_log("[kld-sndusb]   unmute ");
            lx_log_line(kctl->id.name);
        }
    }
    up_read(&card->controls_rwsem);
    kfree(uval);
    kfree(uinfo);
    return changed;
}

void kld_family_after_probe(void)
{
    struct snd_card *card = NULL;
    struct snd_pcm *pcm = NULL;
    for (int i = 0; i < 300 && !pcm; i++) {
        pcm = find_pcm(&card);
        if (!pcm)
            msleep(100);
    }
    if (!pcm) {
        lx_log("[kld-sndusb] no pcm device on any card after 30 s\n");
        lx_result("FAIL no pcm device");
        return;
    }
    lx_log("[kld-sndusb] card '");
    lx_log(card->id);
    lx_log("' pcm found\n");
    dump_pcms(card);
    int unmuted = unmute_playback(card);
    lx_log("[kld-sndusb] unmuted playback ctls=");
    lx_log_u((unsigned long)unmuted);
    lx_log("\n");

    struct file whole_file;
    memset(&whole_file, 0, sizeof(whole_file));
    struct snd_pcm_substream *sub = NULL;
    int err = snd_pcm_open_substream(pcm, SNDRV_PCM_STREAM_PLAYBACK,
                                     &whole_file, &sub);
    if (err < 0 || !sub) {
        lx_log("[kld-sndusb] open_substream failed\n");
        lx_result("FAIL open_substream");
        return;
    }

    struct snd_pcm_hw_params params;
    choose_params(&params, 1);
    err = snd_pcm_kernel_ioctl(sub, SNDRV_PCM_IOCTL_HW_PARAMS, &params);
    if (err < 0) {
        lx_log("[kld-sndusb] strict hw_params failed, letting the driver choose\n");
        choose_params(&params, 0);
        err = snd_pcm_kernel_ioctl(sub, SNDRV_PCM_IOCTL_HW_PARAMS, &params);
    }
    if (err < 0) {
        lx_log("[kld-sndusb] hw_params failed\n");
        lx_result("FAIL hw_params");
        snd_pcm_release_substream(sub);
        return;
    }
    // keep the stream running when the ring empties (the bridge's back-pressure
    // and a one-shot tone both want this).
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
        lx_log("[kld-sndusb] sw_params failed\n");
        lx_result("FAIL sw_params");
        snd_pcm_release_substream(sub);
        return;
    }
    err = snd_pcm_kernel_ioctl(sub, SNDRV_PCM_IOCTL_PREPARE, NULL);
    if (err < 0) {
        lx_log("[kld-sndusb] prepare failed\n");
        lx_result("FAIL prepare");
        snd_pcm_release_substream(sub);
        return;
    }

    struct snd_pcm_runtime *run = sub->runtime;
    unsigned int frames = (unsigned int)run->buffer_size;
    unsigned int rate = run->rate;
    unsigned int channels = run->channels;
    lx_log("[kld-sndusb] prepared state=");
    lx_log_u((unsigned long)run->state);
    lx_log(" buf=");
    lx_log_u(frames);
    lx_log(" rate=");
    lx_log_u(rate);
    lx_log(" ch=");
    lx_log_u(channels);
    lx_log("\n");

    // kurono.kld.audio=1: this PCM is the sink of Kurono's AudioServer (the same
    // broker ring the sndhda family proves); an ungranted attach is the normal
    // task-1 tone path.
    extern int lx_audio_bridge_start(struct snd_pcm_substream *);
    extern unsigned int lx_audio_drained(void);
    extern unsigned int lx_audio_played(void);
    extern unsigned int lx_audio_submitted(void);
    extern unsigned int lx_audio_drops(void);
    if (lx_audio_bridge_start(sub) == 0) {
        lx_log("[kld-sndusb] audio bridge attached\n");
        for (int i = 0; i < 400; i++) {
            msleep(100);
            if (lx_audio_drained() >= 8)
                break;
        }
        char bres[128];
        unsigned int sub_n = lx_audio_submitted(), played = lx_audio_played(),
                     drained = lx_audio_drained();
        scnprintf(bres, sizeof(bres),
                  "%s rate=%u frames=%u submitted=%u played=%u drained=%u drops=%u",
                  (played >= 1 && drained >= 1) ? "PASS BRIDGE" : "FAIL BRIDGE no periods crossed",
                  rate, frames, sub_n, played, drained, lx_audio_drops());
        lx_log("[kld-sndusb] ");
        lx_log(bres);
        lx_log("\n");
        lx_result(bres);
        return;
    }

    size_t bytes = (size_t)frames * channels * 2;
    void *buf = kmalloc(bytes, GFP_KERNEL);
    if (!buf) {
        lx_result("FAIL no tone buffer");
        snd_pcm_release_substream(sub);
        return;
    }
    fill_tone(buf, frames, rate, channels, 440);
    snd_pcm_sframes_t wrote = snd_pcm_kernel_write(sub, buf, frames);
    kfree(buf);
    lx_log("[kld-sndusb] wrote=");
    lx_log_u((unsigned long)wrote);
    lx_log(" state=");
    lx_log_u((unsigned long)run->state);
    lx_log("\n");
    if (wrote < (snd_pcm_sframes_t)frames) {
        lx_log("[kld-sndusb] pcm write short\n");
        lx_result("FAIL pcm write short");
        snd_pcm_release_substream(sub);
        return;
    }
    if (run->state == SNDRV_PCM_STATE_PREPARED) {
        err = snd_pcm_kernel_ioctl(sub, SNDRV_PCM_IOCTL_START, NULL);
        if (err < 0) {
            lx_log("[kld-sndusb] start failed\n");
            lx_result("FAIL start");
            snd_pcm_release_substream(sub);
            return;
        }
    } else if (run->state != SNDRV_PCM_STATE_RUNNING) {
        lx_log("[kld-sndusb] not prepared/running after write\n");
        lx_result("FAIL unexpected pcm state");
        snd_pcm_release_substream(sub);
        return;
    }
    // the usb class driver pumps the buffer out through isochronous URBs; the
    // host -audiodev wav is where the tone lands. keep the stream open while
    // the rig captures it, then report what the core did.
    for (int i = 0; i < 30; i++)
        msleep(100);
    unsigned int fmt = (unsigned int)run->format;
    unsigned int periods = run->periods;
    char res[96];
    scnprintf(res, sizeof(res), "PASS rate=%u fmt=%u frames=%u periods=%u",
              rate, fmt, frames, periods);
    lx_log("[kld-sndusb] ");
    lx_log(res);
    lx_log("\n");
    lx_result(res);
}

// end
