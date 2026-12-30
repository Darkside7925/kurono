// kcrash files on KURONO, little endian, version 1, fnv-1a 32. disk needs kurono.kcrash=1
// and a partition; failure paths only overwrite preallocated files in place.
// KCRASH.LOG 1 MiB: 4 KiB header { u32 magic 'KCRH', u32 version, u32 next slot, u32 count, u32
// fnv(bytes 0..15) }, then 16 slots of 4 KiB at 4096 + i * 4096, each a 128 byte Record.
// KDRIVERS.CFG 4 KiB: { u32 magic 'KDRV', u16 version, u16 count, u32 fnv(bytes 16..4095), u32
// reserved }, then 64 entries of 32 bytes { char family[16], u8 policy (0 enabled, 1 disabled,
// 2 nostop), u8 pad[3], u32 fails, u32 last_fail_boot, u32 reserved }.
// KBOOT.CFG 512 B: { u32 magic 'KBOT', u16 version, u16 pad, u32 boot_count, u32 flags (bit0
// recovery once, bit1 previous kernel once), char last_good[32], ..., fnv(0..507) at 508 }.
#pragma once
#include <stdint.h>

namespace KCrash {

enum Kind : uint16_t { KIND_KLD = 1 };
enum Result : uint16_t { RES_RESTARTING = 1, RES_GAVE_UP = 2 };

struct __attribute__((packed)) Record {
    uint32_t magic;        // 'KCR1'
    uint16_t version;
    uint16_t kind;
    uint32_t boot_id;      // KBOOT.CFG boot counter, 0 without the disk
    uint32_t seq;
    uint64_t uptime_ms;
    uint64_t rtc;          // yyyymmddhhmmss, 0 if the rtc is unreadable
    uint32_t stop_code;    // reserved
    char     family[16];
    uint32_t bdf;
    uint16_t vendor;
    uint16_t device;
    int32_t  pid;
    int32_t  rc;
    int32_t  signal;       // 9 = killed by the supervisor (hang), 0 = unknown
    uint32_t pad0;
    uint64_t fault_addr;   // 0 = not known
    uint16_t attempt;
    uint16_t result;
    uint32_t pad1;
    char     action[32];
    uint32_t checksum;     // fnv-1a over the first 124 bytes
};
static_assert(sizeof(Record) == 128, "kcrash record is 128 bytes");

// once, from a kernel process (it reads and maybe creates the files).
void BootInit(bool disk);
// a fresh 512-byte KBOOT.CFG (boot counter 0, no flags): the installer writes
// it so a new install has the boot watch from its first start.
void BootFileImage(uint8_t* out512);
bool FamilyDisabled(const char* family);
// fill the header fields, push to the ring, print "[kcrash] ...", and try to
// write it to KCRASH.LOG (kept in memory and retried when the disk is busy).
void Report(Record& r);
// the supervisor gave a family up: bump its KDRIVERS.CFG fail counter.
void NoteGiveUp(const char* family);
// write records / KDRIVERS.CFG that a busy disk deferred. cheap when nothing
// is pending; the supervisor calls it from its poll loop.
void FlushPending();
bool Pending();

// recovery (R7) reads: the newest record found on disk at BootInit (or the
// newest of this boot), and the KDRIVERS.CFG table. policy: 0 enabled,
// 1 disabled, 2 nostop. SetDriverPolicy creates the entry when missing and
// writes the file through the normal pending flush.
bool LastRecord(Record* out);
int  DriverCount();
bool DriverAt(int i, char* family16, uint8_t* policy, uint32_t* fails);
bool SetDriverPolicy(const char* family, uint8_t policy);

}  // namespace KCrash

// KPANIC.LOG in KURONO root holds 16 slots of 8 KiB of plain text panic and user fault records.
// a panic also keeps its record in the minidump page, so the next boot can write it out if the
// panic-time write failed. kurono.kpanic=0 keeps records in memory only.
namespace KPanicLog {

constexpr uint32_t SLOT_BYTES = 8192;
constexpr int      SLOTS      = 16;

// small freestanding text builder the record writers share
struct Buf {
    char* b; uint32_t p; uint32_t mx;
    void c(char ch) { if (p + 1 < mx) { b[p++] = ch; b[p] = 0; } }
    void s(const char* t) { while (t && *t) c(*t++); }
    void sn(const char* t, int n) { for (int i = 0; i < n && t && t[i]; i++) c(t[i]); }
    void u(uint64_t v) { char t[24]; int k = 0; if (!v) t[k++] = '0'; while (v) { t[k++] = (char)('0' + v % 10); v /= 10; } while (k) c(t[--k]); }
    void x(uint64_t v) { s("0x"); static const char h[] = "0123456789ABCDEF"; bool on = false; for (int i = 15; i >= 0; i--) { int d = (int)((v >> (i * 4)) & 15); if (d || on || i == 0) { c(h[d]); on = true; } } }
    void x16(uint64_t v) { static const char h[] = "0123456789abcdef"; for (int i = 15; i >= 0; i--) c(h[(v >> (i * 4)) & 15]); }
};

// fnv-1a 64 over n bytes, continuing from h (start with OFFSET)
constexpr uint64_t OFFSET = 0xCBF29CE484222325ull;
uint64_t Hash(const void* p, uint64_t n, uint64_t h);
// the running kernel's build id (hash of its .text), computed once
uint64_t BuildId();
// the last `lines` lines of the serial log into out (whole lines)
void LogTail(Buf& o, int lines);
// the record header line for a new record: "KCRASH 1 seq=N kind=K\n"
void Header(Buf& o, const char* kind);
// a finished record (NUL terminated text, < SLOT_BYTES). panic = from the panic
// path: written to the disk at once and kept in the minidump page; otherwise
// queued for FlushPending. a busy store drops a user record (counted).
void Commit(const char* rec, uint32_t len, bool panic);
// a freeze record: like the panic path, but the disk write gives up after
// limit_ms so a wedged disk path cannot hold the recorder
bool CommitFreeze(const char* rec, uint32_t len, uint32_t limit_ms);
// one unseen kind=FREEZE record from an earlier boot: fills out with its text,
// marks it seen on disk (flushed by FlushPending) and returns true
bool TakeFreezeNotice(char* out, uint32_t cap);
// the same for the newest record of any other kind: a panic
bool TakePanicNotice(char* out, uint32_t cap);
// disklog worker: BootInit once, FlushPending every second
void BootInit();
void FlushPending();
// read side (kos crash): records newest first, i = 0..Count()-1
int  Count();
bool Get(int i, char* out, uint32_t cap);
const char* Status();   // where the records live, for kos crash list

}  // namespace KPanicLog

// end of file.
