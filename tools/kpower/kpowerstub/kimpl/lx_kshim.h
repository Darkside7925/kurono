#pragma once
#include <linux/kernel.h>
void lx_log(const char *s);
void lx_log_u(unsigned long v);
void lx_log_line(const char *s);
void lx_os_sleep_ns(unsigned long long ns);
int lx_os_thread_create(void (*fn)(void *), void *arg);
int lx_os_write_file_atomic(const char *path, const char *data, unsigned long len);
int lx_os_remove_file(const char *path);
int lx_acpi_broker_mode(void);
long lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1,
		    unsigned long a2, unsigned long a3);
