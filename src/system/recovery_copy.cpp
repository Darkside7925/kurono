// recovery_copy: the protected recovery kernel copy (see recovery_copy.h).
#include "recovery_copy.h"
#include "bootcfg.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../fs/kvfs.h"
#include "../kernel/pmm.h"
#include "../kernel/kcrash.h"

namespace {

const char* const IMG83 = "KRECOV  EFI";
const char* const TAG83 = "KRECOV  TAG";
const uint32_t TAG_BYTES = 512;
const uint64_t HEADROOM = 4ull << 20;   // later refreshes fit in place

void sapp(char* d, int cap, const char* s) {
    int n = 0; while (d[n]) n++;
    while (s && *s && n < cap - 1) d[n++] = *s++;
    d[n] = 0;
}
void sdec(char* d, int cap, uint64_t v) {
    char t[24]; int n = 0;
    if (!v) t[n++] = '0';
    while (v && n < 23) { t[n++] = (char)('0' + v % 10); v /= 10; }
    char r[24]; int k = 0;
    while (n) r[k++] = t[--n];
    r[k] = 0;
    sapp(d, cap, r);
}
void shex(char* d, int cap, uint64_t v) {
    char r[17]; int k = 0;
    for (int i = 15; i >= 0; i--) r[k++] = "0123456789abcdef"[(v >> (i * 4)) & 15];
    r[k] = 0;
    sapp(d, cap, r);
}
bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

// "KSLOTA.EFI" -> "KSLOTA  EFI". false for a name that is not 8.3.
bool to83(const char* n, char out[12]) {
    for (int i = 0; i < 11; i++) out[i] = ' ';
    out[11] = 0;
    int i = 0, o = 0;
    while (n[i] && n[i] != '.' && o < 8) { char c = n[i++]; out[o++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
    if (n[i] && n[i] != '.') return false;
    if (n[i] == '.') i++;
    o = 8;
    while (n[i] && o < 11) { char c = n[i++]; out[o++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
    return n[i] == 0 && out[0] != ' ';
}

bool looks_like_pe(const uint8_t* p, uint64_t n) {
    if (n < 0x200 || p[0] != 'M' || p[1] != 'Z') return false;
    uint32_t pe = (uint32_t)p[0x3C] | ((uint32_t)p[0x3D] << 8) | ((uint32_t)p[0x3E] << 16) | ((uint32_t)p[0x3F] << 24);
    return pe + 4 < n && p[pe] == 'P' && p[pe + 1] == 'E' && p[pe + 2] == 0 && p[pe + 3] == 0;
}

// write `len` bytes into a root file: in place when it exists and is big
// enough (whole lbas, no fat change), else create it.
bool put_file(const char* n83, const uint8_t* data, uint64_t len, char* msg, int cap) {
    uint64_t have = 0;
    if (DiskLog::StatRootFile(n83, &have) == 0) {
        uint64_t lba = 0, span = 0; uint32_t size = 0;
        const uint32_t gen = DiskLog::VolumeGen();
        if (DiskLog::RootFileExtent(n83, &lba, &span, &size) != 0 || size < len) {
            sapp(msg, cap, "the old recovery copy is too small or fragmented: delete KRECOV.* from the KURONO partition");
            return false;
        }
        uint32_t lb = DiskLog::LbaSize() ? DiskLog::LbaSize() : 512;
        static uint8_t chunkbuf[65536];
        for (uint64_t off = 0; off < size; off += 65536) {
            uint32_t chunk = (uint32_t)((size - off) < 65536 ? (size - off) : 65536);
            for (uint32_t k = 0; k < chunk; k++) chunkbuf[k] = (off + k < len) ? data[off + k] : 0;
            uint32_t n = (chunk + lb - 1) / lb * lb;
            for (uint32_t k = chunk; k < n; k++) chunkbuf[k] = 0;
            if (off + n > span || !DiskLog::WriteRootExtent(lba + off / lb, chunkbuf, n, gen)) {
                sapp(msg, cap, "writing the recovery copy failed");
                return false;
            }
        }
        return true;
    }
    int wr = DiskLog::WriteRootFile(n83, data, (uint32_t)len);
    if (wr != 0) { sapp(msg, cap, "creating the recovery copy failed: "); sapp(msg, cap, DiskLog::RootFileMsg(wr)); return false; }
    return true;
}

}  // namespace

namespace RecoveryCopy {

bool Present() {
    uint64_t a = 0, b = 0;
    return DiskLog::StatRootFile(IMG83, &a) == 0 && a > 0 && DiskLog::StatRootFile(TAG83, &b) == 0 && b > 0;
}

bool Refresh(const char* src, char* msg, int cap) {
    msg[0] = 0;
    // the source: the argument, else the confirmed slot file in the KURONO root.
    char name[40];
    name[0] = 0;
    if (!src || !src[0]) {
        BootCfg::State s;
        if (!BootCfg::Read(&s)) { sapp(msg, cap, "KBOOT.CFG is missing on the KURONO partition"); return false; }
        const char* pick = s.last_good[0] ? s.last_good : s.current;
        if (!pick[0] || seq(pick, "EMBEDDED")) {
            sapp(msg, cap, "the confirmed kernel is the one inside BOOTX64.EFI, which is not reachable from here: give a file, e.g. kos recovery refresh /path/kurono.efi");
            return false;
        }
        for (int i = 0; i < 39 && pick[i]; i++) { name[i] = pick[i]; name[i + 1] = 0; }
        src = name;
    }
    uint8_t* img = nullptr;
    uint64_t len = 0, cap_bytes = 0;
    char n83[12];
    if (src[0] == '/') {
        int sz = KVFS::GetFileSize(src);
        if (sz <= 0) { sapp(msg, cap, "cannot read "); sapp(msg, cap, src); return false; }
        len = (uint64_t)sz;
        cap_bytes = (len + 0xFFFFFull) & ~0xFFFFFull;
        img = (uint8_t*)PMM::AllocBytes(cap_bytes);
        if (!img || KVFS::ReadFile(src, img, (uint32_t)len) != (int)len) {
            if (img) PMM::FreeBytes(img, cap_bytes);
            sapp(msg, cap, "cannot read "); sapp(msg, cap, src); return false;
        }
    } else {
        if (!to83(src, n83) || DiskLog::StatRootFile(n83, &len) != 0 || !len) {
            sapp(msg, cap, "no "); sapp(msg, cap, src); sapp(msg, cap, " in the KURONO root"); return false;
        }
        cap_bytes = (len + 0xFFFFFull) & ~0xFFFFFull;
        img = (uint8_t*)PMM::AllocBytes(cap_bytes);
        if (!img || DiskLog::ReadRootFile(n83, img, cap_bytes, nullptr) != 0) {
            if (img) PMM::FreeBytes(img, cap_bytes);
            sapp(msg, cap, "cannot read "); sapp(msg, cap, src); return false;
        }
    }
    if (!looks_like_pe(img, len)) {
        PMM::FreeBytes(img, cap_bytes);
        sapp(msg, cap, "that file is not an EFI image");
        return false;
    }
    // new files get headroom so a later refresh fits in place.
    uint64_t want = ((len + HEADROOM - 1) & ~(HEADROOM - 1)) + HEADROOM;
    uint64_t cur = 0;
    bool exists = DiskLog::StatRootFile(IMG83, &cur) == 0;
    uint8_t* pad = nullptr;
    const uint8_t* wdata = img;
    uint64_t wlen = len;
    if (!exists) {
        pad = (uint8_t*)PMM::AllocBytes(want);
        if (!pad) { PMM::FreeBytes(img, cap_bytes); sapp(msg, cap, "not enough memory"); return false; }
        for (uint64_t k = 0; k < want; k++) pad[k] = k < len ? img[k] : 0;
        wdata = pad; wlen = want;
    }
    bool ok = put_file(IMG83, wdata, wlen, msg, cap);
    if (pad) PMM::FreeBytes(pad, want);
    // read it back before the tag makes it startable.
    if (ok) {
        uint64_t have2 = 0;
        ok = false;
        if (DiskLog::StatRootFile(IMG83, &have2) == 0 && have2 >= len) {
            uint64_t rcap = (have2 + 0xFFFFFull) & ~0xFFFFFull;
            uint8_t* back = (uint8_t*)PMM::AllocBytes(rcap);
            if (back) {
                ok = DiskLog::ReadRootFile(IMG83, back, rcap, nullptr) == 0;
                for (uint64_t k = 0; ok && k < len; k++) if (back[k] != img[k]) ok = false;
                PMM::FreeBytes(back, rcap);
            }
        }
        if (!ok) sapp(msg, cap, "the recovery copy does not read back the same: not marked usable");
    }
    PMM::FreeBytes(img, cap_bytes);
    if (!ok) return false;
    // the tag last: build id, date, source.
    static uint8_t tag[TAG_BYTES];
    for (uint32_t i = 0; i < TAG_BYTES; i++) tag[i] = 0;
    char t[400];
    t[0] = 0;
    sapp(t, sizeof(t), "kurono recovery copy\nbuild ");
    shex(t, sizeof(t), KPanicLog::BuildId());
    sapp(t, sizeof(t), "\ndate " __DATE__ " " __TIME__ "\nsource ");
    sapp(t, sizeof(t), src);
    sapp(t, sizeof(t), "\nbytes ");
    sdec(t, sizeof(t), len);
    sapp(t, sizeof(t), "\n");
    for (int i = 0; t[i] && i < (int)TAG_BYTES; i++) tag[i] = (uint8_t)t[i];
    if (!put_file(TAG83, tag, TAG_BYTES, msg, cap)) return false;
    sapp(msg, cap, "recovery copy written from "); sapp(msg, cap, src); sapp(msg, cap, " (");
    sdec(msg, cap, len / (1024 * 1024)); sapp(msg, cap, " MB)");
    SerialLogger::Log("[recovery_copy] "); SerialLogger::Log(msg); SerialLogger::Log("\r\n");
    return true;
}

bool RefreshIfMissing() {
    if (Present()) return true;
    char msg[240];
    bool ok = Refresh(nullptr, msg, sizeof(msg));
    if (!ok) { SerialLogger::Log("[recovery_copy] not refreshed: "); SerialLogger::Log(msg); SerialLogger::Log("\r\n"); }
    return ok;
}

int Command(int argc, const char** argv, char* out, int mx) {
    out[0] = 0;
    const char* sub = argc >= 3 ? argv[2] : "status";   // argv[0]=kos argv[1]=recovery
    if (seq(sub, "refresh")) {
        Refresh(argc >= 4 ? argv[3] : nullptr, out, mx - 1);
        sapp(out, mx, "\n");
    } else {
        uint64_t a = 0;
        if (Present() && DiskLog::StatRootFile(IMG83, &a) == 0) {
            sapp(out, mx, "recovery copy: KRECOV.EFI in the KURONO root, ");
            sdec(out, mx, a / (1024 * 1024)); sapp(out, mx, " MB\n");
            static uint8_t tag[TAG_BYTES + 1];
            if (DiskLog::ReadRootFile(TAG83, tag, TAG_BYTES, nullptr) == 0) {
                tag[TAG_BYTES] = 0;
                sapp(out, mx, (const char*)tag);
            }
        } else sapp(out, mx, "recovery copy: none yet (kos recovery refresh makes it; the boot watch makes it after a confirmed boot)\n");
        BootCfg::State s;
        if (BootCfg::Read(&s)) {
            sapp(out, mx, (s.flags & BootCfg::F_RECOVERY_COPY) ? "the last recovery boot ran from the copy\n" : "the last recovery boot ran the built-in kernel\n");
        }
    }
    int n = 0; while (out[n]) n++;
    return n;
}

}  // namespace RecoveryCopy

// end of file.
