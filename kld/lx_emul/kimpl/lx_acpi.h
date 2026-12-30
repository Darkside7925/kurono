// lx_acpi: ACPICA inside a KLD container, kernel context.
//
// the pinned tree's drivers/acpi/acpica sources are compiled a second time
// here, the way linux builds them (__KERNEL__, KGEN headers), so the
// interpreter itself needs no libc. the OS services it calls come from
// lx_acpi_osl.c; the physical table provider and the namespace bring-up live
// in lx_acpi_tables.c.
//
// end

#ifndef KLD_LX_ACPI_H
#define KLD_LX_ACPI_H

#include <linux/types.h>

// a value S3a had to seed into the firmware's NVS area for the DSDT's
// module-level code to expose \_SB.PC02 (and with it the touchpad). the name
// is resolved to its field address in the first table load, then the final
// load serves it through the SystemMemory handler.
struct lx_acpi_seed {
    const char *name;
    u64 value;
    u64 addr;
    u32 bit;
    u32 len;
    u32 resolved;
};

// generated into build/<family>/acpi_blob by tools/gen_acpi_blob.py; the
// laptop tables themselves are never tracked.
struct lx_acpi_blob_table {
    u32 length;
    u32 offset;
};
extern const unsigned char lx_acpi_blob_data[];
extern const struct lx_acpi_blob_table lx_acpi_blob_tables[];
extern const unsigned int lx_acpi_blob_ntables;

enum lx_acpi_provider {
    LX_ACPI_PROVIDER_NONE = 0,
    LX_ACPI_PROVIDER_BLOB,
    LX_ACPI_PROVIDER_BROKER,
};

// provider + namespace bring-up. returns 0 when the namespace is up.
int lx_acpi_set_provider(enum lx_acpi_provider provider);
int lx_acpi_init(struct lx_acpi_seed *seeds, int nseeds);

// the S3a enumerator, same lines and field order, through lx_log.
int lx_acpi_i2chid_scan(void);

// every opregion/port/config write the AML performs, logged once per distinct
// (space, address, width) with the executing method, and printed as a table
// when the run is over. broker mode refuses writes not on the (empty)
// allowlist: they never reach real hardware.
int lx_acpi_write_note(const char *space, u64 addr, u32 width);
void lx_acpi_write_census(void);

// true when the provider is the laptop broker (real hardware behind writes).
int lx_acpi_broker_mode(void);

// companions for exactly the namespace nodes the touchpad path uses.
struct acpi_device;
struct device;
struct pci_dev;
struct acpi_device *lx_acpi_companion_path(const char *path);
int lx_acpi_set_companion(struct device *dev, const char *path);
void lx_acpi_attach_pci_companion(struct pci_dev *pdev);

// C4: a platform device for an ACPI node, built from its _CRS by upstream
// acpi_dev_get_resources(). returns it NOT yet added, so the caller can point
// the register model at its memory resources first.
struct platform_device;
struct platform_device *lx_acpi_platform_device_alloc(const char *path);
int lx_acpi_gsi_to_irq(u32 gsi);

// provider side (lx_acpi_tables.c): mem returns NULL outside the provider's
// own arena, in which case the OSL falls back to a zero page.
void *lx_acpi_provider_mem(u64 where, unsigned long len);
u64 lx_acpi_provider_rsdp(void);

// hardware hooks the provider may install: blob mode leaves them NULL and the
// OSL returns zero, broker mode routes them through the kernel's ACPI ops.
extern long (*lx_acpi_port_read_hook)(unsigned long port, unsigned int width);
extern long (*lx_acpi_port_write_hook)(unsigned long port, unsigned int width,
                                       unsigned long value);
extern long (*lx_acpi_pci_read_hook)(unsigned int seg, unsigned int bus,
                                     unsigned int dev, unsigned int fn,
                                     unsigned int reg, unsigned int width);
extern long (*lx_acpi_pci_write_hook)(unsigned int seg, unsigned int bus,
                                      unsigned int dev, unsigned int fn,
                                      unsigned int reg, unsigned int width,
                                      unsigned long value);

// what the file-mode run reported and what the container reports.
extern unsigned long lx_acpi_opregion_reads;
// 1 = SystemMemory writes are shadowed, never stored (always on in broker mode).
extern int lx_acpi_shadow_writes;
int lx_acpi_power_ec_install(const char *path);
int lx_acpi_power_notify(const char *bid, u32 event);
// ACPI ids of the battery / AC adapters and the lid's _LID, for laptops whose
// firmware names are BAT1, ACAD, ... instead of BAT0/ADP0.
int lx_acpi_power_bid(const char *hid, char *out, unsigned long n);
int lx_acpi_power_lid_state(void);
int lx_acpi_power_add_platform(const char *hid);
unsigned long lx_acpi_power_ec_refused(void);
extern unsigned long lx_acpi_opregion_writes;
extern unsigned long lx_acpi_port_reads;
extern unsigned long lx_acpi_pci_reads;

// measurement hook, null unless a test sets it: every opregion access the aml makes
// (space, write?, address, width, value). it lists what _REG, _BST, _Qxx and friends
// touch. pci addresses are bus<<16|dev<<8|fn.
extern void (*lx_acpi_trace_hook)(const char *space, int write, u64 addr,
                                  u32 width, u64 value);

#endif

// end of file.
