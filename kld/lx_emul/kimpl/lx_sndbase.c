
#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/input.h>
#include <linux/component.h>
#include <linux/acpi.h>
#include <linux/i2c.h>
#include <linux/dmi.h>
#include <sound/intel-dsp-config.h>
#include <sound/hda_codec.h>
#include "hda_generic.h"
#include "hda_component.h"

#include "lx_kshim.h"

// sound/hda/intel-dsp-config.c, container view
int snd_intel_dsp_driver_probe(struct pci_dev *pci)
{
    (void)pci;
    return SND_INTEL_DSP_DRIVER_LEGACY;
}

// sound/pci/hda/hda_component.c, container view
// the companion-amp manager (TAS2781/CS35L41 on I2C/SPI) needs an ACPI device
// tree and a component-master bus that this container does not have. -ENODEV
// makes the codec driver's fixup skip the companion path and carry on with the
// plain HDA link, which is what a machine without those amps does.
int hda_component_manager_init(struct hda_codec *cdc,
                               struct hda_component_parent *parent, int count,
                               const char *bus, const char *hid,
                               const char *match_str,
                               const struct component_master_ops *ops)
{
    (void)cdc; (void)parent; (void)count;
    (void)bus; (void)hid; (void)match_str; (void)ops;
    return -ENODEV;
}

void hda_component_manager_free(struct hda_component_parent *parent,
                                const struct component_master_ops *ops)
{
    (void)parent; (void)ops;
}

int hda_component_manager_bind(struct hda_codec *cdc,
                               struct hda_component_parent *parent)
{
    (void)cdc; (void)parent;
    return -ENODEV;
}

void hda_component_manager_playback_hook(struct hda_component_parent *parent,
                                         int action)
{
    (void)parent; (void)action;
}

// hda_component_manager_unbind() is a header inline that always calls this;
// with no master ever added there is nothing to unbind.
void component_unbind_all(struct device *parent, void *data)
{
    (void)parent; (void)data;
}

void hda_component_acpi_device_notify(struct hda_component_parent *parent,
                                      acpi_handle handle, u32 event, void *data)
{
    (void)parent; (void)handle; (void)event; (void)data;
}

int hda_component_manager_bind_acpi_notifications(struct hda_codec *cdc,
                                                  struct hda_component_parent *parent,
                                                  acpi_notify_handler handler,
                                                  void *data)
{
    (void)cdc; (void)parent; (void)handler; (void)data;
    return -ENODEV;
}

void hda_component_manager_unbind_acpi_notifications(struct hda_codec *cdc,
                                                     struct hda_component_parent *parent,
                                                     acpi_notify_handler handler)
{
    (void)cdc; (void)parent; (void)handler;
}

// the codec fixups ask how many I2C/SPI clients an ACPI companion would need.
// There is no I2C/SPI audio bus in the container, so the count is zero.
int i2c_acpi_client_count(struct acpi_device *adev)
{
    (void)adev;
    return 0;
}

struct acpi_device *acpi_dev_get_first_match_dev(const char *hid, const char *uid,
                                                s64 hrv)
{
    (void)hid; (void)uid; (void)hrv;
    return NULL;
}

// no SMBIOS OEM strings, no LED class
const struct dmi_device *dmi_find_device(int type, const char *name,
                                         const struct dmi_device *from)
{
    (void)type; (void)name; (void)from;
    return NULL;
}

// hda_generic.c defines these only under CONFIG_SND_HDA_GENERIC_LEDS, which
// this family leaves off (its Kconfig would pull LEDS_CLASS into the base
// config). The declaration is unconditional, so the vendor codec's LED fixups
// need a body; -ENODEV is exactly what the config-off inline returns.
//
int snd_hda_gen_add_mute_led_cdev(struct hda_codec *codec,
                                  int (*callback)(struct led_classdev *,
                                                  enum led_brightness))
{
    (void)codec; (void)callback;
    return -ENODEV;
}

int snd_hda_gen_add_micmute_led_cdev(struct hda_codec *codec,
                                     int (*callback)(struct led_classdev *,
                                                     enum led_brightness))
{
    (void)codec; (void)callback;
    return -ENODEV;
}

// end of file.
