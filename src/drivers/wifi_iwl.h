#pragma once

#include "../kernel/types.h"

struct WifiDevice;   // fwd (drivers/wifi_dev.h)

class WifiIwl {
public:
    // this probes the intel radio and registers it when the device matches.
    static bool TryRegister();

    // is this driver the registered radio?
    static bool Active();

private:
    // the WifiRadioOps the stack calls (all take our ctx)
    static bool op_start(void* ctx);
    static void op_stop(void* ctx);
    static bool op_set_channel(void* ctx, int ch);
    static bool op_config_bss(void* ctx, const uint8_t bssid[6], const char* ssid);
    static bool op_set_key(void* ctx, int idx, const uint8_t* key, int key_len, int type);
    static bool op_tx_frame(void* ctx, const uint8_t* buf, int len);
    static int  op_rx_poll(void* ctx, uint8_t* buf, int buf_max);
    static int  op_get_signal(void* ctx);
    static bool op_load_firmware(void* ctx, const uint8_t* blob, int len);
};
// end of file.
