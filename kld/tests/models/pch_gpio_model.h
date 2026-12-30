// pch_gpio_model: a behavioural Intel PCH GPIO community block for the MMIO seam. It models what
// pinctrl-intel and gpiolib's irqchip touch: REVID/CAPLIST/PADBAR, PAD_OWN, PADCFGLOCK, HOSTSW_OWN,
// GPI_IS/GPI_IE and the PADCFG0..3 of every pad that the driver's community tables declare. The pad
// numbering and group layout follow pinctrl-meteorpoint.c.

#ifndef KLD_PCH_GPIO_MODEL_H
#define KLD_PCH_GPIO_MODEL_H

#include <linux/types.h>

#define PCH_GPIO_MAX_COMMUNITIES 8

// one MTP community's memory range and pin window. groups are per community,
// copied from pinctrl-meteorpoint.c's mtps_communityN_gpps tables.
void pch_gpio_model_init(int idx, u64 base, unsigned long len);
void pch_gpio_model_set_irq(int irq);
void pch_gpio_model_set_level(int pin, int level);
int pch_gpio_model_get_level(int pin);
void pch_gpio_model_set_ie(int pin, int on);
void pch_gpio_model_ack(int pin);
unsigned int pch_gpio_model_padcfg0(int pin);
int pch_gpio_model_is(int pin);
int pch_gpio_model_ie(int pin);
int pch_gpio_model_hostown(int pin);
int pch_gpio_model_locked(int pin);
unsigned long pch_gpio_model_irqs(void);

#endif

// end of file.
