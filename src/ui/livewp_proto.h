#pragma once
#include <stdint.h>

#define KWP_SYSCALL      0x4B575043u   // "KWPC", outside the linux syscall space
#define KWP_MAGIC        0x3150574Bu   // "KWP1" at the start of every ring
#define KWP_VERSION      1u
#define KWP_MAX_SLOTS    4
#define KWP_MAX_OUT      4
#define KWP_PATH_MAX     256
#define KWP_HDR_BYTES    4096u         // slot pixels start page aligned after this
// the catalog the daemon writes for settings > appearance: one line per playable
// source, tab separated: src, kind, title, thumb file, thumb w, thumb h, info.
// thumbs are raw 0xAARRGGBB rows.
#define KWP_CATALOG      "/system/run/livewp/catalog.tsv"
#define KWP_THUMB_DIR    "/system/run/livewp"
#define KWP_THUMB_W      160
#define KWP_THUMB_H      100

enum KwpOp {
    KWP_OP_HELLO  = 1,   // () -> KWP_VERSION, or <0 when the caller is not the daemon
    KWP_OP_STATE  = 2,   // (struct kwp_state* user) -> 0; what to play where
    KWP_OP_ATTACH = 3,   // (out, memfd, clip fps * 1000, src_gen) -> 0; ring header filled in first
    KWP_OP_DETACH = 4,   // (out) -> 0
    KWP_OP_FAIL   = 5,   // (out, src_gen) -> 0; that source cannot play: off until it changes
    KWP_OP_LOG    = 6,   // (const char* user, len) -> 0; one line to the serial log
    KWP_OP_SCANNED = 7,  // (scan_gen) -> 0; the catalog for that scan request is written
    KWP_OP_STAT   = 8,   // (out, decode_us, frames) -> 0; per-output decode cost for [livewp]
    KWP_OP_READ   = 9,   // (const char name83[12], off, len, void* buf) -> bytes; a KURONO root file
    KWP_OP_LISTROOT = 10,// (char* buf, cap) -> bytes; "NAME.EXT\tsize\n" per *.KVD in the KURONO root
    KWP_OP_TOOL   = 11,  // (which) -> 0; make a packed tool runnable: 1 = /usr/bin/ffmpeg (FFMPEG.ELF)
    KWP_OP_DISKS  = 12,  // (char* buf, cap) -> bytes; "idx\tname\tbytes\tsector\n" per block device
    KWP_OP_DISKREAD = 13,// (dev | len << 8, part_off, off, void* buf) -> bytes; read only, and only the
                         // partition tables (part_off 0, the first 34 sectors) or inside an NTFS volume
                         // that starts at part_off: the wallpaper engine library on the windows partition
};

enum KwpSlotState { KWP_FREE = 0, KWP_WRITING = 1, KWP_READY = 2, KWP_SHOWN = 3 };

enum KwpFit { KWP_FIT_FILL = 0, KWP_FIT_FIT = 1, KWP_FIT_STRETCH = 2, KWP_FIT_CENTER = 3 };

// pause reasons, bit set in k_paused / kwp_out.paused
enum KwpPause {
    KWP_P_COVERED = 1u << 0,   // a full screen / maximised window hides it
    KWP_P_LOCKED  = 1u << 1,   // the lock screen is up
    KWP_P_BATTERY = 1u << 2,   // on battery with the battery policy "pause"
    KWP_P_POWER   = 1u << 3,   // power plan "power saver" with that policy "pause"
    KWP_P_OFF     = 1u << 4,   // kurono.wallpaper.anim=0 or no source for this output
};

struct kwp_slot {
    volatile uint32_t state;   // KwpSlotState
    volatile uint32_t epoch;   // timeline epoch the picture belongs to
    volatile uint64_t idx;     // timeline index it shows
};

// page 0 of every ring memfd
struct kwp_ring {
    uint32_t magic, version;
    uint32_t w, h, stride;           // slot geometry: output size, bytes per row (>= w * 4)
    uint32_t nslots;                 // 2..KWP_MAX_SLOTS
    uint64_t slot_off[KWP_MAX_SLOTS];// byte offset of each slot's pixels (page aligned)
    struct kwp_slot slot[KWP_MAX_SLOTS];
    // written by the kernel. k_seq is a seqlock over the timeline
    // fields (odd while the kernel writes them): read seq, fields, seq again.
    volatile uint32_t k_seq;
    volatile uint32_t k_epoch;
    volatile uint32_t k_paused;      // KwpPause bits
    volatile uint64_t k_clock;       // timeline index due now (the compositor's clock)
    volatile uint64_t k_shown;       // index on screen, ~0 before the first frame
    volatile uint64_t k_base_idx;    // the epoch's timeline origin
    volatile uint64_t k_clip_base_us;
    volatile uint64_t k_clip_step_us;// clip microseconds per timeline index
    volatile uint32_t k_period_us;   // real microseconds per timeline index
    volatile uint32_t k_frames;      // frames shown since attach (stats)
    // written by the daemon
    volatile uint32_t d_frames;      // frames published since attach
    volatile uint32_t d_drops;       // indices skipped because decode was late
};

// one output's assignment, filled by OP_STATE
struct kwp_out {
    uint32_t live;                   // 1: this output wants a ring (has a source, anim on)
    uint32_t x, y, w, h;             // placement and size in the virtual desktop
    uint32_t fit;                    // KwpFit
    uint32_t paused;                 // KwpPause bits right now
    uint32_t attached;               // the kernel holds a ring for it
    uint32_t src_gen;                // bumped when path / fit change: re-attach (also on w / h)
    uint32_t bg;                     // 0xAARRGGBB bar colour for fit / center
    uint32_t fps_cap;                // the frame-rate cap option (0 = the clip's own)
    char     path[KWP_PATH_MAX];     // clip source (a vfs path, see kwallpaperd)
};

struct kwp_state {
    uint32_t version;
    uint32_t gen;                    // bumped on every change
    uint32_t nout;
    uint32_t slots;                  // ring depth the kernel wants (kurono.wallpaper.slots)
    uint32_t workers;                // decode threads per ring (kurono.wallpaper.workers)
    uint32_t quit;                   // 1: nothing to play or scan, the daemon may exit
    uint32_t scan_gen;               // != the last one scanned: rewrite the catalog (settings asked)
    uint32_t scan_done;              // the last scan request the kernel saw finished
    uint64_t now_us;                 // kernel clock, for the logs
    struct kwp_out out[KWP_MAX_OUT];
};

// a source "kurono:NAME.KVD" is a file in the root of the KURONO fat32
// partition (8.3 name; drop it there from windows, it is L: on the laptop). it
// streams through KWP_OP_READ: never loaded whole, never in the kvfs.
#define KWP_ROOT_PREFIX  "kurono:"

// end of file.
