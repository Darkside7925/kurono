/* ahci family build view for the CONFIG_ATA_ACPI gate.
 *
 * the configured tree has CONFIG_ATA_ACPI=y (x86_64_defconfig), and libata-core
 * / libata-eh then call libata-acpi.c, which needs the ACPICA interpreter. the
 * KLD acpi container is the only family allowed to talk ACPI (the broker only
 * grants the ACPI ops to it), so this family builds the same shape a kernel
 * with CONFIG_ATA_ACPI=n does: no ACPI methods, no _GTM/_STM, no dock events.
 * every object in the family gets this force-include, so the struct ata_port
 * layout stays consistent.
 */
#undef CONFIG_ATA_ACPI
