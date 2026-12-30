// kpower_test: host check of the power poller name lookups and output.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <linux/delay.h>
#include <linux/acpi.h>
#include <linux/power_supply.h>
#include <linux/platform_device.h>
#include "kimpl/lx_kshim.h"
#include "kimpl/lx_acpi.h"
#include "kimpl/lx_broker.h"
#include "power/kpower.h"

int lx_main_argc;
char **lx_main_argv;
int lx_acpi_shadow_writes;

static int g_bid_calls;
static char g_last_write[128];
static int g_last_len;
static char g_bat_name[32], g_ac_name[32];

void lx_log(const char *s) { (void)s; }
void lx_log_u(unsigned long v) { (void)v; }
void lx_log_line(const char *s) { (void)s; }
void lx_os_sleep_ns(unsigned long long ns) { (void)ns; }
void msleep(unsigned int ms) { (void)ms; }
int lx_os_thread_create(void (*fn)(void *), void *arg) { fn(arg); return 0; }
int lx_os_write_file_atomic(const char *path, const char *data, unsigned long len)
{
	(void)path;
	if (len >= sizeof(g_last_write)) len = sizeof(g_last_write) - 1;
	memcpy(g_last_write, data, len);
	g_last_write[len] = 0;
	g_last_len = (int)len;
	return 0;
}
int lx_os_remove_file(const char *path) { (void)path; g_last_write[0] = 0; return 0; }
int lx_acpi_broker_mode(void) { return 1; }
long lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1,
		    unsigned long a2, unsigned long a3)
{
	(void)op; (void)a0; (void)a1; (void)a2; (void)a3;
	return 0;
}
void *lx_acpi_provider_map(u64 where, unsigned long len)
{
	(void)where; (void)len;
	static unsigned char page[4096];
	return page;
}
void lx_acpi_write_census(void) {}
int lx_acpi_power_ec_install(const char *path) { (void)path; return 0; }
int lx_acpi_power_notify(const char *bid, u32 event) { (void)bid; (void)event; return 0; }
int lx_acpi_power_bid(const char *hid, char *out, unsigned long n)
{
	g_bid_calls++;
	const char *nm = NULL;
	if (!strcmp(hid, "PNP0C0A")) nm = "BAT1";
	else if (!strcmp(hid, "ACPI0003")) nm = "ACAD";
	if (!nm) return -1;
	strlcpy(out, nm, n);
	return 0;
}
int lx_acpi_power_lid_state(void) { return 1; }
int lx_acpi_power_add_platform(const char *hid) { (void)hid; return 0; }

acpi_status acpi_get_devices(const char *hid, acpi_walk_callback cb,
			     void *ctx, void **rv)
{
	(void)rv;
	if (!strcmp(hid, "PNP0C0A") || !strcmp(hid, "PNP0C0D"))
		cb((acpi_handle)0x100, 0, ctx, NULL);
	return AE_OK;
}
acpi_status acpi_get_handle(acpi_handle parent, const char *path, acpi_handle *out)
{
	(void)parent; (void)path; (void)out;
	return AE_NOT_FOUND;
}
acpi_status acpi_evaluate_integer(acpi_handle h, const char *name, void *args, u64 *out)
{
	(void)h; (void)name; (void)args; (void)out;
	return AE_NOT_FOUND;
}

static struct power_supply g_bat, g_ac;
struct power_supply *power_supply_get_by_name(const char *name)
{
	if (!strcmp(name, "BAT1")) return &g_bat;
	if (!strcmp(name, "ACAD")) return &g_ac;
	return NULL;
}
int power_supply_get_property(struct power_supply *psy, enum power_supply_property p,
			      union power_supply_propval *v)
{
	v->intval = 0;
	if (psy == &g_bat) {
		switch (p) {
		case POWER_SUPPLY_PROP_ENERGY_NOW: v->intval = 5000; return 0;
		case POWER_SUPPLY_PROP_ENERGY_FULL: v->intval = 10000; return 0;
		case POWER_SUPPLY_PROP_POWER_NOW: v->intval = 0; return 0;
		case POWER_SUPPLY_PROP_STATUS: v->intval = POWER_SUPPLY_STATUS_FULL; return 0;
		default: return -1;
		}
	}
	if (p == POWER_SUPPLY_PROP_ONLINE) { v->intval = 1; return 0; }
	return -1;
}
void power_supply_put(struct power_supply *psy) { (void)psy; }

static int fails;
static void check(const char *what, int ok, const char *why)
{
	printf("kpower_test %-30s %s%s%s\n", what, ok ? "PASS" : "FAIL",
	       ok || !why ? "" : " ", ok || !why ? "" : why);
	if (!ok) fails++;
}

int main(void)
{
	char *argv[] = { (char *)"kpower", (char *)"--power", (char *)"10", NULL };
	lx_main_argc = 3;
	lx_main_argv = argv;
	g_bid_calls = 0;
	memset(g_last_write, 0, sizeof(g_last_write));
	int arg_ok = kpower_args() == 1;
	int start_ok = kpower_start() == 0;
	check("three poll rounds ran", arg_ok && start_ok && g_last_len > 0,
	      "kpower_start did not run the rounds");
	check("battery file content", strncmp(g_last_write, "50\tfull\t", 8) == 0,
	      g_last_write);
	check("names looked up once", g_bid_calls == 2, "looked up every round");
	printf("kpower_test %s\n", fails ? "FAIL" : "PASS");
	return fails ? 1 : 0;
}
