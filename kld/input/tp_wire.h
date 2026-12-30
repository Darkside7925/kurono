// one touchpad report as the driver container hands it to the kernel: contacts in
// micrometres on the pad, the clickpad button and the pad's own timestamp. shared by
// kld/lx_emul/kimpl/lx_tp_bridge.c and src/kernel/kld_touch.cpp.

#ifndef KURONO_TP_WIRE_H
#define KURONO_TP_WIRE_H

#define TPW_MAGIC 0x31575054u   // "TPW1"
#define TPW_MAX 5
#define TPW_HELLO 1u            // the first frame of a driver: start over

struct tp_wire_contact {
    unsigned char active, palm, pad0, pad1;
    int x, y, major;            // micrometres
};

struct tp_wire {
    unsigned int magic, flags;
    int pad_w_um, pad_h_um;
    unsigned int buttons;
    unsigned int scan_us;       // the pad's clock, 0 when it has none
    struct tp_wire_contact c[TPW_MAX];
};

#endif
// end of file.
