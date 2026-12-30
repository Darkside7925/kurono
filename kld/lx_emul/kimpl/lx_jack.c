// lx_emul: the software-only input device behind CONFIG_SND_JACK_INPUT_DEV.
//
// That symbol is promptless and follows INPUT (which CONFIG_VT selects), so the
// ALSA core's jack.c and hda_jack.c call input_allocate_device /
// input_register_device / input_event. A KLD container has no input layer and
// no evdev, and the jack is a software-only state whose kctls still work (the
// ALSA core reports the jack state to whoever asks). A static zeroed input_dev
// is handed out so the jack construction succeeds without creating a device.
//
// Separate from lx_sndbase.c because BOTH sound families that link the ALSA
// core need it (sndhda and the usb-audio family), while the rest of
// lx_sndbase.c is the HDA controller's bottom layer.
//
// Compiled in KERNEL context, like every kimpl file, so the prototypes are
// checked against the real headers.

#include <linux/kernel.h>
#include <linux/input.h>

static struct input_dev lx_jack_input_dev;

struct input_dev *input_allocate_device(void)
{
    return &lx_jack_input_dev;
}

void input_free_device(struct input_dev *dev)
{
    (void)dev;
}

int input_register_device(struct input_dev *dev)
{
    (void)dev;
    return 0;
}

void input_unregister_device(struct input_dev *dev)
{
    (void)dev;
}

void input_set_capability(struct input_dev *dev, unsigned int type,
                          unsigned int code)
{
    (void)dev; (void)type; (void)code;
}

void input_event(struct input_dev *dev, unsigned int type, unsigned int code,
                 int value)
{
    (void)dev; (void)type; (void)code; (void)value;
}

// end of file.
