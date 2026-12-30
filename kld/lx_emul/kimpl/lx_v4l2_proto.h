// wire format of the kld v4l2 bridge, shared by the container and the kernel
// (src/kernel/kld_v4l2.cpp includes this file). plain types only.
#ifndef KLD_LX_V4L2_PROTO_H
#define KLD_LX_V4L2_PROTO_H

#define LXV4L_MAGIC      0x4B563431u
#define LXV4L_SLOTS      8u
#define LXV4L_DATA       16384u
#define LXV4L_SLOT_PAGES 5u     /* 1 header page + data */
#define LXV4L_PAGES      (1u + LXV4L_SLOTS * LXV4L_SLOT_PAGES)
#define LXV4L_FILES      32u
#define LXV4L_NODES      8u

#define LXV4L_OP_OPEN  1u
#define LXV4L_OP_IOCTL 2u
#define LXV4L_OP_MMAP  3u

#define LXV4L_S_FREE    0u
#define LXV4L_S_QUEUED  1u
#define LXV4L_S_SERVING 2u
#define LXV4L_S_DONE    3u

struct lxv4l_node {
    unsigned int live;          /* a capture node is registered */
    unsigned int minor;
    char card[32];
};

struct lxv4l_hdr {
    unsigned int magic;
    volatile unsigned int doorbell;     /* kernel bumps, the worker waits */
    volatile unsigned int close_bits;   /* kernel sets a file bit, container releases and clears */
    unsigned int pad;
    volatile unsigned int ev[LXV4L_FILES];   /* poll mask per file */
    struct lxv4l_node node[LXV4L_NODES];
};

struct lxv4l_slot {
    volatile unsigned int state;
    unsigned int op, file, node, cmd, pad;
    long long result;
    unsigned long long offset, length, map_va;
};

#define LXV4L_SLOT_OFF(i) ((1u + (i) * LXV4L_SLOT_PAGES) * 4096u)
#define LXV4L_DATA_OFF(i) (LXV4L_SLOT_OFF(i) + 4096u)

/* broker ops 0xC0..0xCF */
#define LX_KLD_OP_V4L_ATTACH 0xC0u  /* a0=ring va, a1=pages */
#define LX_KLD_OP_V4L_DONE   0xC1u  /* a0=slot */
#define LX_KLD_OP_V4L_EVENT  0xC2u  /* a0=bit mask of files whose poll mask changed */
#define LX_KLD_OP_V4L_NODES  0xC3u  /* node table changed */
#define LX_KLD_OP_V4L_CLOSED 0xC4u  /* a0=file id, release done */

#endif
