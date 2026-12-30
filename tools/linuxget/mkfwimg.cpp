// mkfwimg - build the setup ISO's Wi-Fi firmware container.
//
// The kernel has no CD reader: the ISO is a FAT ESP the EFI loaders read, and
// the one way to carry files into the kernel is an embedded image (the
// KURONO_KLD_FW pattern: a ustar the kernel unpacks). The raw Wi-Fi set is
// ~45 MB, over the ISO growth budget, and the only decompressor the kernel
// already has is KMemXLZ4 (src/kernel/kmemx_lz4.cpp, used by the memory
// engine). So this tool compresses each fetched file as one lz4 block with
// that exact codec - the kernel decodes with the same code - and writes one
// flat container:
//
//   "KFW2"                      4 bytes magic
//   u32 count                   number of entries
//   per entry, repeated count times:
//     u8  kind                 0 = firmware (-> /system/lib/firmware/<name>)
//                              1 = doc      (-> /system/share/wifi-firmware/<name>)
//     u8  method               0 = raw (file did not compress), 1 = lz4
//     u16 name_len
//     u32 osize                 original bytes
//     u32 csize                 stored bytes
//     name[name_len]            basename (the driver's request name for kind 0)
//     data[csize]               lz4 block (method 1) or the bytes (method 0)
//
// Little endian. The kernel unpacks each entry at boot
// (src/system/wifi_fw.cpp), so the native Wi-Fi driver (src/drivers/
// wifi_iwl.cpp IWL_FW_DIR) and the KLD container read ucode from the same
// /system/lib/firmware they read a download into.
//
// usage: mkfwimg <dir> <out.bin> [--limit MB]
//
//

#include "kernel/kmemx_lz4.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <dirent.h>
#include <string>
#include <vector>
#include <algorithm>
#include <sys/stat.h>

static bool read_file(const std::string& p, std::vector<uint8_t>& out) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return false; }
    fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    bool ok = n == 0 || fread(out.data(), 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    return ok;
}

static void put_u16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back((uint8_t)x); v.push_back((uint8_t)(x >> 8));
}
static void put_u32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; i++) v.push_back((uint8_t)(x >> (8 * i)));
}

// firmware the drivers ask by name; everything else the tree carries is a doc
// (WHENCE and the licence texts). kept as an allowlist of doc names so a future
// firmware extension cannot silently land in the doc directory.
static bool is_doc(const std::string& n) {
    return n == "WHENCE" || n == "LICENSE" || n == "wireless-regdb-LICENSE" ||
           n.rfind("LICENCE.", 0) == 0 || n.rfind("LICENSE.", 0) == 0;
}

// relative paths of every regular file below dir ("mediatek/x.bin", "a.ucode").
static void walk(const std::string& base, const std::string& rel, std::vector<std::string>& out) {
    std::string dir = rel.empty() ? base : base + "/" + rel;
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    for (struct dirent* e; (e = readdir(d)); ) {
        std::string n = e->d_name;
        if (n.empty() || n[0] == '.') continue;
        if (n.size() > 5 && n.substr(n.size() - 5) == ".part") continue;
        if (n.find(' ') != std::string::npos) continue;
        struct stat st;
        std::string p = dir + "/" + n;
        std::string r = rel.empty() ? n : rel + "/" + n;
        if (stat(p.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) walk(base, r, out);
        else if (S_ISREG(st.st_mode)) out.push_back(r);
    }
    closedir(d);
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s <dir> <out.bin> [--limit MB]\n", argv[0]); return 2; }
    std::string dir = argv[1], out = argv[2];
    long limit_mb = 0;
    for (int i = 3; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--limit")) limit_mb = atol(argv[i + 1]);

    std::vector<std::string> names;
    walk(dir, "", names);
    if (names.empty()) { fprintf(stderr, "mkfwimg: no files in %s\n", dir.c_str()); return 1; }
    std::sort(names.begin(), names.end());   // reproducible ISO

    std::vector<uint8_t> outbuf;
    outbuf.insert(outbuf.end(), { 'K', 'F', 'W', '2' });
    put_u32(outbuf, (uint32_t)names.size());
    std::vector<uint8_t> scratch(KMemXLZ4::SCRATCH_BYTES);
    uint64_t raw = 0, stored = 0;
    int nfw = 0, ndoc = 0, nlz4 = 0, nraws = 0;
    for (const std::string& n : names) {
        if (n.size() > 0xFFFF) { fprintf(stderr, "mkfwimg: name too long %s\n", n.c_str()); return 1; }
        std::vector<uint8_t> data;
        if (!read_file(dir + "/" + n, data)) { fprintf(stderr, "mkfwimg: read %s failed\n", n.c_str()); return 1; }
        std::vector<uint8_t> comp((size_t)KMemXLZ4::CompressBound((int)data.size()));
        int c = data.empty() ? 0 : KMemXLZ4::Compress(data.data(), (int)data.size(), comp.data(),
                                                     (int)comp.size(), scratch.data());
        int method = 0;
        const uint8_t* body = data.data();
        uint32_t csize = (uint32_t)data.size();
        if (c > 0 && (uint32_t)c < data.size()) { method = 1; body = comp.data(); csize = (uint32_t)c; nlz4++; }
        else nraws++;
        uint8_t kind = is_doc(n) ? 1 : 0;
        if (kind == 0) nfw++; else ndoc++;
        outbuf.push_back(kind);
        outbuf.push_back((uint8_t)method);
        put_u16(outbuf, (uint16_t)n.size());
        put_u32(outbuf, (uint32_t)data.size());
        put_u32(outbuf, csize);
        outbuf.insert(outbuf.end(), n.begin(), n.end());
        outbuf.insert(outbuf.end(), body, body + csize);
        raw += data.size();
        stored += csize;
    }
    FILE* f = fopen(out.c_str(), "wb");
    if (!f) { fprintf(stderr, "mkfwimg: cannot write %s\n", out.c_str()); return 1; }
    bool ok = fwrite(outbuf.data(), 1, outbuf.size(), f) == outbuf.size();
    fclose(f);
    if (!ok) { fprintf(stderr, "mkfwimg: write failed\n"); return 1; }
    printf("mkfwimg: %d firmware + %d docs, %llu bytes raw -> %zu bytes stored (%.1f%%), %d lz4 %d raw\n",
           nfw, ndoc, (unsigned long long)raw, outbuf.size(),
           raw ? 100.0 * (double)outbuf.size() / (double)raw : 0.0, nlz4, nraws);
    if (nraws > 0)
        printf("mkfwimg: %d file(s) stored raw (did not compress)\n", nraws);
    if (limit_mb && (long)outbuf.size() > limit_mb * 1000000L) {
        fprintf(stderr, "mkfwimg: %zu bytes over the %ld MB limit\n", outbuf.size(), limit_mb);
        return 1;
    }
    return 0;
}

// end of file.
