// kpower: reads the upstream power_supply properties of battery.c / ac.c every
// 5 s and publishes them. poll-only: no SCI, no GPE, no EC port, no _Qxx. the
// methods read the EC's memory-mapped RAM window; every write they attempt is
// shadowed by the OSL (lx_acpi_tables.c), never stored.
//
//   /run/kld/battery  "<pct>\t<charging|discharging|full|unknown>\t<minutes|-1>\n"
//                     pct = energy_now * 100 / energy_full, minutes from the
//                     present power (to empty, or to full while charging); the
//                     file is REMOVED when the battery is absent
//   KLD_OP_ACPI_EVENT type AC (0/1), LID (0 closed, 1 open), STATUS (alive)
//
// in blob mode (the saved laptop tables, no hardware) a scripted model of the
// EC window drives the whole thing, see kpower_model_*.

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

#define KP_FILE "/run/kld/battery"
#define KP_EC "\\_SB.PC00.LPCB.EC0"

extern int lx_main_argc;
extern char **lx_main_argv;
extern int kld_init_ac(void) __attribute__((weak));
extern int kld_init_battery(void) __attribute__((weak));
void *lx_acpi_provider_map(u64 where, unsigned long len);

static int kp_active;
static int kp_only;
static long kp_run_s;          // 0 = forever
static volatile int kp_done;

int kpower_args(void)
{
    for (int i = 1; i < lx_main_argc; i++) {
        // battery, charger and lid with no touchpad driver
        if (lx_main_argv[i] && !strcmp(lx_main_argv[i], "--power-only"))
            kp_active = kp_only = 1;
        if (lx_main_argv[i] && !strcmp(lx_main_argv[i], "--power")) {
            kp_active = 1;
            if (i + 1 < lx_main_argc && lx_main_argv[i + 1] &&
                lx_main_argv[i + 1][0] >= '0' && lx_main_argv[i + 1][0] <= '9') {
                long v = 0;
                for (const char *p = lx_main_argv[i + 1]; *p >= '0' && *p <= '9'; p++)
                    v = v * 10 + (*p - '0');
                kp_run_s = v;
            }
        }
    }
    return kp_active;
}

int kpower_only(void)
{
    return kp_only;
}

// scripted EC window (blob mode only)
// addresses are the survey's: ERAX = SystemMemory 0xFE500400. the script is a
// list of stages by second; the poller applies whatever stage is due.
#define ERAX 0xFE500400ull

static void m_bits(u64 addr, u8 mask, u8 val)
{
    u8 *p = lx_acpi_provider_map(addr, 1);

    if (p)
        *p = (u8)((*p & ~mask) | (val & mask));
}

static void m_w16(u64 addr, u16 v)
{
    m_bits(addr, 0xff, (u8)v);
    m_bits(addr + 1, 0xff, (u8)(v >> 8));
}

static void m_battery(int present, int state, unsigned int rem10, unsigned int full10, int amps_ma)
{
    m_bits(ERAX + 0xBE, 0x01, present ? 1 : 0);          // BA1P
    m_bits(ERAX + 0xC1, 0xff, (u8)state);                // B1ST
    m_w16(ERAX + 0xC2, (u16)rem10);                      // B1RC (x10 mWh)
    m_w16(ERAX + 0xC6, 15000);                           // B1FV mV
    m_w16(ERAX + 0xC8, 15000);                           // B1DV mV
    m_w16(ERAX + 0xCA, (u16)full10);                     // B1DC
    m_w16(ERAX + 0xCC, (u16)full10);                     // B1FC
    m_w16(ERAX + 0xD2, (u16)(s16)amps_ma);               // B1AC (negative while discharging)
    m_bits(ERAX + 0xC0, 0x01, 0);
}

static int kp_stage;

static void model_apply(long t)
{
    struct { long at; int id; } st[] = {
        { 0, 1 },     // 72 %, discharging, 15 W
        { 20, 2 },    // AC plugged: charging
        { 40, 3 },    // 100 %: full
        { 60, 4 },    // battery absent
        { 80, 5 },    // lid closed
        { 95, 6 },    // lid open
        { 110, 7 },   // garbage everywhere
    };

    for (unsigned int i = 0; i < sizeof(st) / sizeof(st[0]); i++) {
        if (t < st[i].at || kp_stage >= st[i].id)
            continue;
        kp_stage = st[i].id;
        switch (st[i].id) {
        case 1:   // full 40960 mWh, now 29500 mWh = 72.02 %, 15000 mW out -> 118 min
            m_battery(1, 1, 2950, 4096, (s16)0xFC17);
            m_bits(ERAX + 0xA3, 0x80, 0);
            m_bits(ERAX + 0xB8, 0x02, 0x02);
            break;
        case 2:   // charging at 15 W: (40960 - 29500) * 60 / 15000 = 45 min
            m_battery(1, 2, 2950, 4096, 1000);
            m_bits(ERAX + 0xA3, 0x80, 0x80);
            break;
        case 3:
            m_battery(1, 0, 4096, 4096, 0);
            break;
        case 4:
            m_bits(ERAX + 0xBE, 0x01, 0);
            break;
        case 5:
            m_bits(ERAX + 0xB8, 0x02, 0);
            break;
        case 6:
            m_bits(ERAX + 0xB8, 0x02, 0x02);
            break;
        case 7: {
            u8 *p = lx_acpi_provider_map(ERAX, 0x100);

            if (p)
                memset(p, 0xFF, 0xFF);
            break;
        }
        }
        lx_log("[kld-power] model stage ");
        lx_log_u((unsigned long)st[i].id);
        lx_log("\n");
    }
}

// one poll round
static int g_ac = -1, g_lid = -1, g_code = -1;
static char g_last[48];
static char g_bat_bid[32], g_ac_bid[32];
static int g_bids_ready;

static long kp_prop(struct power_supply *psy, enum power_supply_property p, int *ok)
{
    union power_supply_propval v;

    if (!psy || power_supply_get_property(psy, p, &v)) {
        *ok = 0;
        return 0;
    }
    *ok = 1;
    return v.intval;
}

static void kp_event(unsigned int type, unsigned int value)
{
    (void)lx_broker_call(LX_KLD_OP_ACPI_EVENT, type, value, 0, 0);
}

static int kp_lid(void)
{
    acpi_handle h;
    u64 v = 0;

    if (ACPI_SUCCESS(acpi_get_handle(NULL, KP_EC, &h)) &&
        ACPI_SUCCESS(acpi_evaluate_integer(h, "LSTE", NULL, &v)))
        return v ? 1 : 0;
    // other machines: the lid device's own method. on this laptop _LID returns
    // the NVS word LIDS, which only a _Qxx refreshes, so it is the fallback.
    if (ACPI_SUCCESS(acpi_get_handle(NULL, "\\_SB.LID0", &h)) &&
        ACPI_SUCCESS(acpi_evaluate_integer(h, "_LID", NULL, &v)))
        return v ? 1 : 0;
    return lx_acpi_power_lid_state();
}

static void kp_lid_check(void)
{
    int lid = kp_lid();

    if (lid >= 0 && lid != g_lid) {
        g_lid = lid;
        lx_log(lid ? "[kld-power] lid 1\n" : "[kld-power] lid 0\n");
        kp_event(3, lid);
    }
}

static void kp_round(int first)
{
    struct power_supply *bat, *ac;
    int ok_e, ok_f, ok_p, ok_s, ok_a;
    long en, ef, pw, status;
    char line[48];
    int code = 0, pct = 0, mins = -1;

    // the firmware names the supplies: BAT1, BATT, ACAD, AC are all common;
    // each lookup walks the acpi namespace, so resolve them once.
    if (!g_bids_ready) {
        lx_acpi_power_bid("PNP0C0A", g_bat_bid, sizeof(g_bat_bid));
        lx_acpi_power_bid("ACPI0003", g_ac_bid, sizeof(g_ac_bid));
        g_bids_ready = 1;
    }
    if (g_bat_bid[0])
        lx_acpi_power_notify(g_bat_bid, first ? 0x81 : 0x80);
    if (g_ac_bid[0])
        lx_acpi_power_notify(g_ac_bid, 0x80);
    bat = g_bat_bid[0] ? power_supply_get_by_name(g_bat_bid) : NULL;
    ac = g_ac_bid[0] ? power_supply_get_by_name(g_ac_bid) : NULL;

    if (bat) {
        en = kp_prop(bat, POWER_SUPPLY_PROP_ENERGY_NOW, &ok_e);
        ef = kp_prop(bat, POWER_SUPPLY_PROP_ENERGY_FULL, &ok_f);
        pw = kp_prop(bat, POWER_SUPPLY_PROP_POWER_NOW, &ok_p);
        status = kp_prop(bat, POWER_SUPPLY_PROP_STATUS, &ok_s);
        code = 1;
        if (ok_s) {
            if (status == POWER_SUPPLY_STATUS_DISCHARGING) code = 2;
            else if (status == POWER_SUPPLY_STATUS_CHARGING) code = 3;
            else if (status == POWER_SUPPLY_STATUS_FULL) code = 4;
        }
        // sanity: unknown/garbage values (0xFFFF.. words, a zero or absurd
        // "full") never become a percentage.
        // 655350000 uWh = 0xFFFF words in x10 mWh units: an unreadable window.
        if (!ok_e || !ok_f || ef <= 0 || en < 0 || en > ef + ef / 4 + 1000000 ||
            ef >= 655350000L || en >= 655350000L) {
            code = 1;
            pct = 0;
        } else {
            pct = (int)((en * 100) / ef);
            if (pct > 100) pct = 100;
            if (ok_p && pw > 0 && pw < 2000000000L) {
                long rate_mw = pw / 1000;

                if (code == 2 && rate_mw > 0)
                    mins = (int)((en / 1000) * 60 / rate_mw);
                else if (code == 3 && rate_mw > 0 && ef > en)
                    mins = (int)(((ef - en) / 1000) * 60 / rate_mw);
            }
        }
        snprintf(line, sizeof(line), "%d\t%s\t%d\n", pct,
                 code == 2 ? "discharging" : code == 3 ? "charging" :
                 code == 4 ? "full" : "unknown", mins);
        if (strcmp(line, g_last)) {
            strlcpy(g_last, line, sizeof(g_last));
            (void)lx_os_write_file_atomic(KP_FILE, line, strlen(line));
            lx_log("[kld-power] battery ");
            lx_log_line(line);
        }
        power_supply_put(bat);
    } else if (g_last[0] || first) {
        g_last[0] = 0;
        (void)lx_os_remove_file(KP_FILE);
        lx_log("[kld-power] battery absent, file removed\n");
    }

    if (ac) {
        long on = kp_prop(ac, POWER_SUPPLY_PROP_ONLINE, &ok_a);

        if (ok_a && (int)(on != 0) != g_ac) {
            g_ac = on != 0;
            lx_log(g_ac ? "[kld-power] ac 1\n" : "[kld-power] ac 0\n");
            kp_event(4, g_ac);
        }
        power_supply_put(ac);
    }
    kp_lid_check();
    g_code = code;
    kp_event(6, code);
}

static void kp_thread(void *arg)
{
    long t = 0;
    int first = 1;

    (void)arg;
    for (;;) {
        if (!lx_acpi_broker_mode())
            model_apply(t);
        kp_round(first);
        first = 0;
        if (kp_run_s && t >= kp_run_s)
            break;
        // the lid once a second: a closed lid should turn the screen off now,
        // not after five. one byte of the same memory window.
        for (int s = 0; s < 5; s++) {
            msleep(1000);
            kp_lid_check();
        }
        t += 5;
    }
    lx_acpi_write_census();   // every write the poll methods attempted, all shadowed
    lx_log("[kld-power] run time over\n");
    kp_done = 1;
}

static acpi_status kp_count_cb(acpi_handle h, u32 level, void *ctx, void **rv)
{
    (void)h; (void)level; (void)rv;
    (*(int *)ctx)++;
    return AE_OK;
}

int kpower_start(void)
{
    int rc, n = 0;

    if (!kp_active)
        return 0;
    // a desktop pc or a vm: nothing to read, so do not stay for it
    acpi_get_devices("PNP0C0A", kp_count_cb, &n, NULL);
    acpi_get_devices("PNP0C0D", kp_count_cb, &n, NULL);
    if (!n) {
        lx_log("[kld-power] no battery and no lid in the acpi tables\n");
        kp_active = 0;
        return 0;
    }
    lx_acpi_shadow_writes = 1;
    if (!lx_acpi_broker_mode())
        model_apply(0);
    rc = lx_acpi_power_ec_install(KP_EC);
    lx_log("[kld-power] ec space handler (runs _REG, no port access) rc=");
    lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
    lx_log("\n");
    if (kld_init_ac) {
        lx_log("[kld-power] ac.c init\n");
        (void)kld_init_ac();
        // ac.c is a platform driver bound through its own ACPI companion: add
        // the device named by the firmware's ACPI0003 node.
        (void)lx_acpi_power_add_platform("ACPI0003");
    }
    if (kld_init_battery) lx_log("[kld-power] battery.c init\n"), (void)kld_init_battery();
    lx_acpi_write_census();   // the writes _REG and the driver adds attempted
    return lx_os_thread_create(kp_thread, NULL);
}

void kpower_wait(void)
{
    if (!kp_active)
        return;
    while (!kp_done)
        msleep(500);
}

// end of file.
