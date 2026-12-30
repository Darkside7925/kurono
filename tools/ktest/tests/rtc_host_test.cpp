#include "../../../src/drivers/rtc.h"
#include <stdio.h>

static int bad = 0;
static void check(const char* what, uint8_t sec, uint8_t min, uint8_t hour, uint8_t b,
                  uint8_t eh, uint8_t em, uint8_t es)
{
    RTC::Time t = RTC::DecodeTime(sec, min, hour, b);
    if (t.h != eh || t.m != em || t.s != es) {
        printf("FAIL %s: got %02u:%02u:%02u want %02u:%02u:%02u\n", what, t.h, t.m, t.s, eh, em, es);
        bad++;
    }
}

int main()
{
    check("24h bcd", 0x59, 0x45, 0x23, 0x02, 23, 45, 59);
    check("12h bcd am 12", 0x00, 0x05, 0x12, 0x00, 0, 5, 0);
    check("12h bcd pm 1", 0x00, 0x05, 0x81, 0x00, 13, 5, 0);
    check("12h bcd pm 12", 0x00, 0x05, 0x92, 0x00, 12, 5, 0);
    check("12h bcd am 11", 0x00, 0x05, 0x11, 0x00, 11, 5, 0);
    check("12h bcd pm 11", 0x00, 0x05, 0x91, 0x00, 23, 5, 0);
    check("12h bin pm 7", 0x00, 0x05, 0x87, 0x04, 19, 5, 0);
    check("12h bin am 12", 0x00, 0x05, 0x0C, 0x04, 0, 5, 0);
    check("12h bin pm 12", 0x00, 0x05, 0x8C, 0x04, 12, 5, 0);
    return bad ? 1 : 0;
}
