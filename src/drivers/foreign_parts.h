#pragma once
// the other systems' partitions on one disk, never written. Every nvme, sata and usb write goes
// through these tables, guard on or off (drivers/diskguard.h). A table lists every partition that was
// on the disk when it was scanned (at its first write, or at boot for nvme). Kurono's own partitions
// are left out:
#include <stdint.h>

namespace ForeignParts {
    enum { MAXP = 48 };
    enum { ST_NONE = 0, ST_SCANNING = 1, ST_READY = 2, ST_FAILED = 3 };
    struct Table {
        volatile int state;
        int n;
        uint64_t lo[MAXP], end[MAXP];   // [lo, end) in device lbas
    };
    typedef bool (*ReadFn)(void* ctx, uint64_t lba, uint32_t count, void* buf);

    // scan the disk now (ss = bytes per lba, cap = lbas). keep_lo/keep_end: a
    // range never listed (keep_end <= keep_lo: none). who: a name for the log.
    // returns the count, -1 = failed (the disk is then read-only).
    int Scan(Table* t, ReadFn rd, void* ctx, uint32_t ss, uint64_t cap,
             uint64_t keep_lo, uint64_t keep_end, const char* who);
    // the write check: true = refuse. a table never scanned is scanned first
    // (rd/ctx/ss/cap as above); a concurrent first write waits for that scan.
    bool Refuse(Table* t, uint64_t lba, uint64_t count,
                ReadFn rd, void* ctx, uint32_t ss, uint64_t cap, const char* who);
    // forget the table (a new medium in the same slot)
    void Reset(Table* t);
    int  Count(const Table* t);   // -1 failed, 0.. listed

    // a narrow lift for gpt repair: at most two lba ranges on one disk. kind 0 =
    // nvme, 1 = sata (id = port), 2 = usb (id = controller * USB_MAX_DEVICES + device).
    // end <= lo clears a slot; the disk guard is never lifted by this.
    void SetGptLift(int kind, int id, uint64_t lo1, uint64_t end1, uint64_t lo2, uint64_t end2);
    bool GptLiftAllows(int kind, int id, uint64_t lba, uint64_t count);

    // post the repair notification on a normal (installed) boot when a table
    // has a repairable damaged copy; setup and recovery turn it off
    void SetNotifyRepair(bool on);

    // kurono.foreignwrite=1
    void SetOff(bool off);
    bool Off();
    // refusals by every table so far
    uint64_t Refused();
}
// end of file.
