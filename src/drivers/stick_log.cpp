#include "stick_log.h"
#include "blockdev.h"
#include "serial.h"
#include "../kernel/heap.h"
#include "../proc/scheduler.h"
#include "../system/kbackup_vol.h"
#include "usb.h"

//
namespace {

constexpr uint32_t SLOTS = 8;
constexpr uint32_t CHUNK = 32768;

int      g_dev = -1;
uint64_t g_slot_off;      // byte offset of this boot's slot on the device
uint32_t g_slot_len;
uint64_t g_done;          // stream bytes already on the stick, whole sectors only
char*    g_buf;

bool starts(const char* p, const char* s) {
    while (*s) if (*p++ != *s++) return false;
    return true;
}

// first byte of the file on the device, 0 = no such file or it is in pieces.
uint64_t file_extent(int dev, uint64_t start_lba, uint64_t sectors, uint32_t* size) {
    static BkVol::Vol v;
    const char* why = "";
    if (!BkVol::Open(&v, dev, start_lba, sectors, false, &why)) return 0;
    BkVol::Ent e;
    uint64_t at = 0;
    if (!v.exfat && BkVol::Find(&v, v.root, "KURONO  LOG", &e) == 0 && e.first >= 2 && e.size >= (1u << 20)) {
        uint32_t need = (e.size + v.clus - 1) / v.clus;
        bool ok = true;
        for (uint32_t c = 0; ok && c + 1 < need; c += CHUNK / 4) {
            uint32_t n = need - 1 - c;
            if (n > CHUNK / 4) n = CHUNK / 4;
            ok = BlockDev::ReadBytes(dev, v.fat_off + (uint64_t)(e.first + c) * 4, n * 4, g_buf);
            for (uint32_t i = 0; ok && i < n; i++)
                ok = (((const uint32_t*)g_buf)[i] & 0x0FFFFFFFu) == e.first + c + i + 1;
        }
        if (ok) { at = v.data_off + (uint64_t)(e.first - 2) * v.clus; *size = e.size; }
    }
    BkVol::Close(&v);
    return at;
}

}  // namespace

bool StickLog::Open() {
    if (g_dev >= 0) return true;
    if (!g_buf) g_buf = (char*)KernelHeap::Alloc(CHUNK);
    if (!g_buf) return false;
    uint32_t size = 0;
    uint64_t at = 0;
    int dev = -1;
    for (int i = 0; i < BlockDev::Count() && !at; i++) {
        BlockDevice* bd = BlockDev::Get(i);
        if (!bd || !starts(bd->driver, "usb")) continue;
        uint64_t lo = 0, end = 0;
        if (!USB::MsdKuronoWindow((int)(intptr_t)bd->ctx, &lo, &end)) continue;
        at = file_extent(i, lo, end - lo, &size);
        dev = i;
    }
    if (!at) return false;
    // the slot after the newest boot; every slot starts with its number.
    uint32_t len = (size / SLOTS) & ~4095u, newest = 0;
    for (uint32_t s = 0; s < SLOTS; s++) {
        if (!BlockDev::ReadBytes(dev, at + (uint64_t)s * len, 64, g_buf)) return false;
        g_buf[63] = 0;
        if (!starts(g_buf, "===== boot ")) continue;
        uint32_t n = 0;
        for (const char* p = g_buf + 11; *p >= '0' && *p <= '9'; p++) n = n * 10 + (uint32_t)(*p - '0');
        if (n > newest) newest = n;
    }
    uint32_t boot = newest + 1;
    g_slot_off = at + (uint64_t)((boot - 1) % SLOTS) * len;
    g_slot_len = len;
    // one 4 KiB header block, then the stream from its first byte.
    for (int i = 0; i < 4096; i++) g_buf[i] = ' ';
    const char* h = "===== boot ";
    int k = 0;
    while (*h) g_buf[k++] = *h++;
    char num[12];
    int d = 0;
    for (uint32_t n = boot; n; n /= 10) num[d++] = (char)('0' + n % 10);
    while (d) g_buf[k++] = num[--d];
    for (h = " =====\r\n"; *h;) g_buf[k++] = *h++;
    g_buf[4094] = '\r'; g_buf[4095] = '\n';
    if (!BlockDev::WriteBytes(dev, g_slot_off, 4096, g_buf)) return false;
    SerialLogger::EnableStreamRing(1u << 20);
    g_done = 0;
    g_dev = dev;
    SerialLogger::Log("[sticklog] boot "); SerialLogger::LogDec((int)boot);
    SerialLogger::Log(" goes to KURONO.LOG on the usb stick\r\n");
    return true;
}

bool StickLog::Save() {
    if (g_dev < 0) return false;
    static const char END[] = "\r\n===== end of this boot's log =====\r\n";
    const uint32_t room = g_slot_len - 4096 - 4096;
    uint64_t total = SerialLogger::StreamTotal();
    if (total > room) total = room;
    while (g_done < total) {
        uint32_t want = (uint32_t)(total - g_done);
        if (want > CHUNK - 4096) want = CHUNK - 4096;
        uint32_t n = SerialLogger::StreamRead(g_done, g_buf, want);
        if (!n) return false;
        uint32_t whole = n;
        if (g_done + n >= total) {
            for (const char* p = END; *p;) g_buf[n++] = *p++;
            whole &= ~4095u;       // the last piece is written again next time
        }
        while (n & 511u) g_buf[n++] = ' ';
        if (!BlockDev::WriteBytes(g_dev, g_slot_off + 4096 + g_done, n, g_buf)) return false;
        bool last = g_done + whole >= total || whole < want;
        g_done += whole;
        if (last) break;
        Scheduler::CondResched();
    }
    return BlockDev::Flush(g_dev);
}

// end of file.
