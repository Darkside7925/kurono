#pragma once
#include <linux/kernel.h>
void *lx_acpi_provider_map(u64 where, unsigned long len);
void lx_acpi_write_census(void);
extern int lx_acpi_shadow_writes;
int lx_acpi_power_ec_install(const char *path);
int lx_acpi_power_notify(const char *bid, u32 event);
int lx_acpi_power_bid(const char *hid, char *out, unsigned long n);
int lx_acpi_power_lid_state(void);
int lx_acpi_power_add_platform(const char *hid);
