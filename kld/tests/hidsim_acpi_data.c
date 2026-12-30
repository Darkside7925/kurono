// hidsim references acpi_gbl_FADT through gpiolib-acpi-core but links no acpica (the
// families define it in acpica/utglobal.o). zeroed storage here keeps code bytes from
// being read as a table, and only hidsim links it so the definition cannot collide.

#include <linux/kernel.h>
#include <linux/acpi.h>

// the real ACPICA FADT type, zeroed: hidsim never enables ACPI hardware and
// its gpiolib-acpi reference only reads boot flags that are absent here (the
// same "no firmware ACPI" state the pre-ACPI shim implemented).
struct acpi_table_fadt acpi_gbl_FADT;

// end of file.
