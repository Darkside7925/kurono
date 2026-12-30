// kld-acpi: shared declarations between the ACPICA OSL and the front end.
// end

#ifndef KLD_ACPI_H
#define KLD_ACPI_H

void kld_phys_add(acpi_physical_address base, void *host, acpi_size len);
int kld_acpi_hid_i2c_scan(void);

extern int kld_osl_broker_mode;
extern acpi_physical_address kld_osl_rsdp;
extern int kld_acpi_quiet;
extern unsigned long kld_sim_pages, kld_port_reads, kld_port_writes, kld_pci_reads, kld_pci_writes;

// --gpupower: SystemMemory opregions inside the MCFG window become pci config
// ops (the broker never maps ecam), and pci config writes reach only the one
// root port and the buses behind it.
int kld_ecam_install(void);
extern int kld_pciw_filter;
extern unsigned kld_pciw_bus, kld_pciw_dev, kld_pciw_fn, kld_pciw_sec, kld_pciw_sub;

#endif
// end of file.
