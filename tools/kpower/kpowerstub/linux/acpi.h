#pragma once
#include <linux/kernel.h>

typedef void *acpi_handle;
typedef int acpi_status;
typedef acpi_status (*acpi_walk_callback)(acpi_handle, u32, void *, void **);
#define AE_OK 0
#define AE_NOT_FOUND 1
#define ACPI_SUCCESS(a) ((a) == 0)
#define ACPI_FAILURE(a) ((a) != 0)
acpi_status acpi_get_devices(const char *hid, acpi_walk_callback cb,
			     void *ctx, void **rv);
acpi_status acpi_get_handle(acpi_handle parent, const char *path,
			    acpi_handle *out);
acpi_status acpi_evaluate_integer(acpi_handle h, const char *name,
				  void *args, u64 *out);
