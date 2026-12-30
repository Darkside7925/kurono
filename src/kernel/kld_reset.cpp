// kld_reset: see kld_reset.h.
#include "kld_reset.h"
#include "kld_broker.h"
#include "../drivers/usb.h"
#include "../proc/scheduler.h"

namespace KldReset {
namespace {

bool seq(const char* a, const char* b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

void put(char* out, int cap, const char* s)
{
    if (!out || cap <= 0) return;
    int n = 0;
    while (out[n] && n < cap - 1) n++;
    while (s && *s && n < cap - 1) out[n++] = *s++;
    out[n] = 0;
}

bool usb_port_reset(const char* family, char* how, int cap)
{
    const int want_bt = seq(family, "btusb");
    const int want_uvc = seq(family, "uvc");
    if (!want_bt && !want_uvc) return false;
    int n = USB::GetDeviceCount();
    for (int i = 0; i < n; i++) {
        const USBDeviceInfo* d = USB::GetDevice(i);
        if (!d || !d->connected) continue;
        bool match = want_bt ? (d->dev_class == 0xE0 && d->dev_subclass == 0x01)
                             : (d->dev_class == 0x0E);
        if (!match) continue;
        if (!USB::ResetPort(d->port)) continue;
        char b[48]; int k = 0;
        const char* p = "usb port reset ("; while (*p) b[k++] = *p++;
        const char* f = family; while (*f) b[k++] = *f++;
        b[k++] = ')'; b[k++] = 0;
        put(how, cap, b);
        return true;
    }
    return false;
}

}  // namespace

bool Device(const char* family, uint32_t bdf, char* how, int cap, uint32_t wait_ms)
{
    (void)wait_ms;
    if (how && cap > 0) how[0] = 0;
    if (!family) return false;
    if (seq(family, "i2chid")) {
        if (bdf && bdf != 0xffffffffu) {
            char m[48]; m[0] = 0;
            if (KldBroker::ResetPciFunction(bdf, m, (int)sizeof(m))) {
                put(how, cap, "i2c controller reset: ");
                put(how, cap, m);
                return true;
            }
            put(how, cap, "i2c controller reset failed: ");
            put(how, cap, m[0] ? m : "no reset method");
            return false;
        }
        put(how, cap, "i2c controller reset: no controller device to reset");
        return false;
    }
    if (usb_port_reset(family, how, cap)) return true;
    if (bdf && bdf != 0xffffffffu) {
        char m[48]; m[0] = 0;
        bool ok = KldBroker::ResetPciFunction(bdf, m, (int)sizeof(m));
        put(how, cap, m[0] ? m : (ok ? "device reset" : "no reset method"));
        return ok;
    }
    put(how, cap, "no device to reset");
    return false;
}

}  // namespace KldReset
// end of file.
