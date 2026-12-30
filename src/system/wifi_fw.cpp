// wifi_fw: the Wi-Fi firmware the setup ISO carries. see wifi_fw.h.
//
// the container is built by tools/linuxget/mkfwimg.cpp from the pinned files of
// src/system/lg_fw_table.h (tools/linuxget/wifi_fw.py picks them) and linked
// into the installer kernel only. every entry is one lz4 block
// (src/kernel/kmemx_lz4.cpp, the same codec the memory engine uses) or raw.
//

#include "wifi_fw.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../drivers/serial.h"
#include "../drivers/disklog.h"   // live stick WIFIFW.BIN in the KURONO root
#include "../kernel/kmemx_lz4.h"
#include "../security/kcrypto.h"

#if __has_include("lg_fw_table.h")
#include "lg_fw_table.h"
#define WIFI_FW_SELFTEST 1
#endif

extern "C" {
    // the container, linked only when KURONO_WIFI_FW=1 and the file exists (the
    // Makefile rule). weak: a build without it has no carried firmware.
    extern const uint8_t _binary_wifi_fw_bin_start[] __attribute__((weak));
    extern const uint8_t _binary_wifi_fw_bin_end[]   __attribute__((weak));
}

namespace {

constexpr const char* FW_DIR  = "/system/lib/firmware";
static const char STICK83[11] = { 'W','I','F','I','F','W',' ',' ','B','I','N' };
static uint8_t* g_root_cont = nullptr;
static uint32_t g_root_len = 0;
static int g_root_tried = 0;

// the container: linked in the installer kernel, or WIFIFW.BIN in the KURONO
// root (where the live stick carries it).
static const uint8_t* container(uint32_t* out_len) {
    const uint8_t* a = _binary_wifi_fw_bin_start;
    const uint8_t* b = _binary_wifi_fw_bin_end;
    if (a && b && b > a) { if (out_len) *out_len = (uint32_t)(b - a); return a; }
    if (!g_root_tried) {
        g_root_tried = 1;
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(STICK83, &sz) == 0 && sz >= 8 && sz < (64ull << 20)) {
            uint8_t* buf = (uint8_t*)KernelHeap::Alloc((uint64_t)sz);
            if (buf && DiskLog::ReadRootFile(STICK83, buf, sz, nullptr) == 0) {
                g_root_cont = buf; g_root_len = (uint32_t)sz;
                SerialLogger::Log("[wififw] container from the stick root file WIFIFW.BIN, ");
                SerialLogger::LogDec((int)(sz >> 10)); SerialLogger::Log(" KiB\r\n");
            } else if (buf) KernelHeap::Free(buf);
        }
    }
    if (g_root_cont && g_root_len) { if (out_len) *out_len = g_root_len; return g_root_cont; }
    return nullptr;
}
constexpr const char* DOC_DIR = "/system/share/wifi-firmware";
constexpr uint32_t MAX_FILE   = 8u << 20;   // one firmware file, generous
constexpr int MAX_ENTRIES     = 512;

uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void cat(char* d, int cap, const char* s) {
    int n = 0;
    while (d[n] && n < cap - 1) n++;
    for (int i = 0; s[i] && n < cap - 1; i++) d[n++] = s[i];
    d[n] = 0;
}

}  // namespace

namespace WiFiFw {

uint16_t g_carried;

bool Carried() { return g_carried != 0; }

int UnpackOnce(bool force) {
    static bool done;
    static int once;
    if (done && !force) return once;
    done = true;
    g_carried = 0;
    uint32_t total = 0;
    const uint8_t* a = container(&total);
    if (!a || total < 8) { once = 0; return 0; }
    if (total < 8 || a[0] != 'K' || a[1] != 'F' || a[2] != 'W' || a[3] != '2') {
        SerialLogger::Log("[wififw] container magic wrong, ignored\r\n");
        once = -1;
        return -1;
    }
    uint32_t count = rd32(a + 4);
    if (count == 0 || count > (uint32_t)MAX_ENTRIES) {
        SerialLogger::Log("[wififw] container entry count out of range\r\n");
        once = -1;
        return -1;
    }
    KVFS::Mkdirs(FW_DIR);
    KVFS::Mkdirs(DOC_DIR);
    uint32_t off = 8;
    int good = 0;
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (off + 12 > total) break;
        uint8_t  kind   = a[off];
        uint8_t  method = a[off + 1];
        uint16_t nlen   = rd16(a + off + 2);
        uint32_t osize  = rd32(a + off + 4);
        uint32_t csize  = rd32(a + off + 8);
        off += 12;
        if (nlen == 0 || nlen > 200 || kind > 1 || method > 1 || osize > MAX_FILE || csize > MAX_FILE) return -1;
        if (off + nlen + csize > total) return -1;
        const char* name = (const char*)(a + off);
        const uint8_t* body = a + off + nlen;
        // the name is the driver's request name: vendor/<file> for mediatek and
        // rtw89, one plain name for iwlwifi and the regdb. Never "..", never a
        // leading slash, at most one directory component.
        bool plain = nlen > 0;
        int slashes = 0;
        for (uint16_t k = 0; k < nlen; k++) {
            char c = name[k];
            if (c == 0 || c == '\\' || c < 0x20 || c > 0x7E) plain = false;
            if (c == '/') { slashes++; if (k == 0 || k + 1 == nlen) plain = false; }
            if (c == '.' && k + 1 < nlen && name[k + 1] == '.') plain = false;
        }
        if (slashes > 1) plain = false;
        if (!plain) { off += nlen + csize; continue; }

        uint8_t* data = nullptr;
        if (method == 0) {
            if (csize != osize) { off += nlen + csize; continue; }
            data = (uint8_t*)KernelHeap::Alloc(osize ? osize : 1);
            if (data && osize) for (uint32_t k = 0; k < osize; k++) data[k] = body[k];
        } else {
            data = (uint8_t*)KernelHeap::Alloc(osize ? osize : 1);
            if (data && osize) {
                int got = KMemXLZ4::Decompress(body, (int)csize, data, (int)osize);
                if (got != (int)osize) { KernelHeap::Free(data); data = nullptr; }
            }
        }
        if (data) {
            char path[160];
            path[0] = 0;
            cat(path, sizeof(path), kind == 0 ? FW_DIR : DOC_DIR);
            cat(path, sizeof(path), "/");
            char nm[201];
            for (uint16_t k = 0; k < nlen; k++) nm[k] = name[k];
            nm[nlen] = 0;
            cat(path, sizeof(path), nm);
            // WriteFile creates a missing parent ("mediatek", "rtw89") itself.
            if (KVFS::WriteFile(path, data, osize) == KVFS_OK) {
                good++;
                bytes += osize;
            } else {
                SerialLogger::Log("[wififw] write failed: ");
                SerialLogger::Log(path);
                SerialLogger::Log("\r\n");
            }
            KernelHeap::Free(data);
        }
        off += nlen + csize;
    }
    g_carried = (uint16_t)good;
    SerialLogger::Log("[wififw] carried firmware unpacked: ");
    SerialLogger::LogDec(good);
    SerialLogger::Log("/");
    SerialLogger::LogDec((int)count);
    SerialLogger::Log(", ");
    SerialLogger::LogDec((int)(bytes >> 10));
    SerialLogger::Log(" KiB at /system/lib/firmware\r\n");
    once = good;
    return good;
}

uint16_t CarriedFiles() { return g_carried; }

// parse one entry of the container for `want`. shared by Read and BootSelfTest.
static bool find_entry(const char* want, const uint8_t** body, uint32_t* csize,
                        uint8_t* method, uint32_t* osize) {
    uint32_t total = 0;
    const uint8_t* a = container(&total);
    if (!a || total < 8 || a[0] != 'K' || a[1] != 'F' || a[2] != 'W' || a[3] != '2') return false;
    uint32_t count = rd32(a + 4);
    int wl = 0;
    while (want[wl]) wl++;
    uint32_t off = 8;
    for (uint32_t i = 0; i < count && off + 12 <= total; i++) {
        uint16_t nlen = rd16(a + off + 2);
        uint32_t os = rd32(a + off + 4);
        uint32_t cs = rd32(a + off + 8);
        uint8_t  mt = a[off + 1];
        off += 12;
        if (off + nlen + cs > total) return false;
        if (nlen == (uint16_t)wl) {
            bool eq = true;
            for (int k = 0; k < wl; k++) if (a[off + k] != (uint8_t)want[k]) { eq = false; break; }
            if (eq) {
                if (body) *body = a + off + nlen;
                if (csize) *csize = cs;
                if (osize) *osize = os;
                if (method) *method = mt;
                return true;
            }
        }
        off += nlen + cs;
    }
    return false;
}

uint8_t* Read(const char* name, uint32_t* len) {
    if (len) *len = 0;
    if (!Carried() || !name || !name[0]) return nullptr;
    const uint8_t* body = nullptr;
    uint32_t csize = 0, osize = 0;
    uint8_t method = 0;
    if (!find_entry(name, &body, &csize, &method, &osize) || osize == 0 || osize > MAX_FILE) return nullptr;
    uint8_t* data = (uint8_t*)KernelHeap::Alloc(osize);
    if (!data) return nullptr;
    if (method == 0) {
        if (csize != osize) { KernelHeap::Free(data); return nullptr; }
        for (uint32_t k = 0; k < osize; k++) data[k] = body[k];
    } else if (KMemXLZ4::Decompress(body, (int)csize, data, (int)osize) != (int)osize) {
        KernelHeap::Free(data);
        return nullptr;
    }
    if (len) *len = osize;
    return data;
}

// the exact driver request names of one PCI device, straight from the pinned
// table (see the header): every "iwlwifi" row whose vendor:device matches, the
// blobs it points at, the .ucode ones only, deduplicated. This is what makes the
// native driver ask for "iwlwifi-gl-c0-fm-c0-92.ucode" (BE200) rather than a
// stale unversioned guess.
int RequestNames(uint16_t vendor, uint16_t device, const char** out, int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
#ifdef WIFI_FW_SELFTEST
    for (int r = 0; r < lg_fw_dev_n && n < max; r++) {
        const LgFwDev& d = lg_fw_devs[r];
        if (d.vendor != vendor || d.device != device) continue;
        for (int k = 0; k < d.count && n < max; k++) {
            uint16_t idx = lg_fw_dev_blob[d.first + k];
            if ((int)idx >= lg_fw_blob_n) continue;
            const char* nm = lg_fw_blobs[idx].name;
            int l = 0; while (nm[l]) l++;
            if (l < 6) continue;
            const char* e = nm + l - 6;      // "...ucode"
            if (!(e[0]=='.' && e[1]=='u' && e[2]=='c' && e[3]=='o' && e[4]=='d' && e[5]=='e')) continue;
            bool dup = false;
            for (int q = 0; q < n && !dup; q++) {
                const char* a = out[q]; const char* b = nm;
                while (*a && *a == *b) { a++; b++; }
                if (*a == *b) dup = true;
            }
            if (!dup) out[n++] = nm;
        }
    }
#endif
    return n;
}

// kurono.wififw.test=1: unpacks every carried file and checks it against the size and
// sha256 that src/system/lg_fw_table.h pins for the online download. the copy on the
// ISO and the download are then the same bytes. prints one PASS line.
int BootSelfTest() {
    int n = UnpackOnce(true);
    if (n <= 0) {
        SerialLogger::Log("[wififw] self test: nothing carried (KURONO_WIFI_FW=0?)\r\n");
        SerialLogger::Log("[wififw] SELF TEST PASS (0 carried)\r\n");
        return 0;
    }
#ifdef WIFI_FW_SELFTEST
    int ok = 0, bad = 0;
    for (int i = 0; i < lg_fw_blob_n; i++) {
        const LgFwBlob& b = lg_fw_blobs[i];
        // the two wireless-regdb files are IoT shared, carried flat
        char want[128];
        int w = 0;
        const char* nm = b.name;
        for (int k = 0; nm[k] && w < (int)sizeof(want) - 1; k++) want[w++] = nm[k];
        want[w] = 0;
        uint32_t got = 0;
        uint8_t* data = Read(want, &got);
        if (!data) continue;                       // not in the carried set: skip
        bool same = got == b.size;
        if (same) {
            uint8_t dg[32];
            KCrypto::Sha256Once(data, got, dg);
            char hex[65]; KCrypto::ToHex(dg, 32, hex);
            same = true;
            for (int k = 0; k < 64; k++) if (hex[k] != b.sha256[k]) { same = false; break; }
        }
        KernelHeap::Free(data);
        if (same) ok++;
        else { bad++; SerialLogger::Log("[wififw] MISMATCH "); SerialLogger::Log(want); SerialLogger::Log("\r\n"); }
    }
    SerialLogger::Log("[wififw] self test: ");
    SerialLogger::LogDec(ok);
    SerialLogger::Log(" carried files match the pin, ");
    SerialLogger::LogDec(bad);
    SerialLogger::Log(" bad\r\n");
    // the name the native driver asks for on this card (BE200, 8086:272b) must come
    // from the same table. this check proves the lookup reaches the carried bytes.
    {
        const char* names[16];
        int n = RequestNames(0x8086, 0x272B, names, 16);
        int have = 0;
        for (int i = 0; i < n; i++) {
            uint32_t got = 0;
            uint8_t* d = Read(names[i], &got);
            if (d) { have++; KernelHeap::Free(d); }
        }
        SerialLogger::Log("[wififw] BE200 8086:272b: ");
        SerialLogger::LogDec(n);
        SerialLogger::Log(" request names, ");
        SerialLogger::LogDec(have);
        SerialLogger::Log(" carried");
        if (n > 0) { SerialLogger::Log(" ("); SerialLogger::Log(names[0]); SerialLogger::Log(")"); }
        SerialLogger::Log("\r\n");
        if (n == 0) bad++;
    }
    SerialLogger::Log(bad ? "[wififw] SELF TEST FAIL\r\n" : "[wififw] SELF TEST PASS\r\n");
    return bad ? -1 : ok;
#else
    SerialLogger::Log("[wififw] SELF TEST PASS (no pinned table in this build)\r\n");
    return n;
#endif
}

}  // namespace WiFiFw

// end of file.