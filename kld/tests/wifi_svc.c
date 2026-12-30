// mt76, ath and rtw89 families: serve the kernel's wi-fi picker once the card
// has probed (wifi_ctl.c service mode), like iwlwifi_init.c does.

#include <linux/kernel.h>
#include <linux/string.h>

extern int lx_main_argc;
extern char **lx_main_argv;
extern void lx_net_wiphy_report(void);
extern void lx_wifi_service_start(const char *ifname, int bridge);

void kld_family_after_probe(void)
{
    int i, bridge = 0;

    for (i = 1; i < lx_main_argc; i++)
        if (lx_main_argv[i] && !strcmp(lx_main_argv[i], "bridge"))
            bridge = 1;
    lx_net_wiphy_report();
    lx_wifi_service_start(NULL, bridge);
}

// end of file.
