// tools/vdso/vdso_test.cpp
//
// Host test for the vDSO page that build_vdso maps into every Kurono process.
// It includes src/linux/vdso_page.h, the same header ld_kurono.cpp uses, so the
// bytes checked here are the bytes the kernel writes.
//
// It runs C ports of the two user-space readers that matter: Go's runtime
// (vdsoInitFromSysinfoEhdr, vdsoFindVersion, vdsoParseSymbols) and musl's
// __vdsosym with checkver.
//
// Usage: vdso_test [--old] [--write FILE]
//   --old       the old page layout: the dynamic array without version tags
//   --write F   write the page under test to F as raw bytes

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../src/linux/vdso_page.h"

using namespace vdso_elf;

alignas(4096) static uint8_t g_page[PAGE_BYTES];
static int g_fails = 0;
static uint64_t g_fault_addr = 0;   // address a Go load would have faulted on (0 = none)

static const char* kSymNames[4] = {
    "__vdso_clock_gettime", "__vdso_gettimeofday", "__vdso_time", "__vdso_getcpu"
};
static const uint64_t kSymOffs[4] = { OFF_CG, OFF_GTOD, OFF_TIME, OFF_GETCPU };

static void check(bool ok, const char* what) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fails++;
}

// The old page had six dynamic entries and no version tags. The rest of the
// page is the new bytes: the readers below only look at the dynamic array.
static void make_old_layout(uint8_t* p) {
    Dyn* dyn = (Dyn*)(p + OFF_DYN);
    Dyn old[6] = {
        { DT_HASH, OFF_HASH }, { DT_STRTAB, OFF_STR }, { DT_SYMTAB, OFF_SYM },
        { DT_STRSZ, 68 }, { DT_SYMENT, sizeof(Sym) }, { DT_NULL, 0 },
    };
    memset(dyn, 0, DYN_BYTES);
    memcpy(dyn, old, sizeof old);
    Phdr* ph = (Phdr*)(p + OFF_PH);
    ph[1].p_filesz = sizeof old;
    ph[1].p_memsz = sizeof old;
}

struct Part { const char* name; uint64_t off; uint64_t size; };

static void check_layout() {
    const Part parts[] = {
        { "ELF header",            0,                 sizeof(Ehdr) },
        { "program headers",       OFF_PH,            2 * sizeof(Phdr) },
        { "stub clock_gettime",    OFF_CG,            sizeof kStubClockGettime },
        { "stub gettimeofday",     OFF_GTOD,          sizeof kStubGettimeofday },
        { "stub time",             OFF_TIME,          sizeof kStubTime },
        { "stub getcpu",           OFF_GETCPU,        sizeof kStubGetcpu },
        { "dynamic",               OFF_DYN,           DYN_BYTES },
        { "hash",                  OFF_HASH,          HASH_BYTES },
        { "versym",                OFF_VERSYM,        VERSYM_BYTES },
        { "verdef base",           OFF_VERDEF,        sizeof(Verdef) },
        { "verdaux base",          OFF_VERDAUX_BASE,  sizeof(Verdaux) },
        { "verdef LINUX_2.6",      OFF_VERDEF_LINUX26, sizeof(Verdef) },
        { "verdaux LINUX_2.6",     OFF_VERDAUX_LINUX26, sizeof(Verdaux) },
        { "symbols",               OFF_SYM,           NUM_SYM * sizeof(Sym) },
        { "strings",               OFF_STR,           sizeof kStrtab },
    };
    const int n = sizeof parts / sizeof parts[0];
    printf("layout:\n");
    bool inpage = true, overlap = false, aligned = true;
    for (int i = 0; i < n; i++) {
        const Part& a = parts[i];
        printf("  %-20s 0x%04llx..0x%04llx (%llu bytes)\n", a.name,
               (unsigned long long)a.off, (unsigned long long)(a.off + a.size),
               (unsigned long long)a.size);
        if (a.off + a.size > PAGE_BYTES) inpage = false;
        for (int j = i + 1; j < n; j++) {
            const Part& b = parts[j];
            if (a.off < b.off + b.size && b.off < a.off + a.size) {
                printf("  overlap: %s and %s\n", a.name, b.name);
                overlap = true;
            }
        }
    }
    if (OFF_DYN % 8 || OFF_HASH % 4 || OFF_VERSYM % 2 || OFF_VERDEF % 4 ||
        OFF_VERDAUX_BASE % 4 || OFF_VERDEF_LINUX26 % 4 || OFF_VERDAUX_LINUX26 % 4 ||
        OFF_SYM % 8)
        aligned = false;
    check(inpage, "every part lies inside the 4096-byte page");
    check(!overlap, "no two parts overlap");
    check(aligned, "every table is aligned for its type");
    check(OFF_DYN + DYN_BYTES <= OFF_HASH, "dynamic array ends before the hash table");
}

// The Go runtime port
struct GoInfo {
    const uint8_t* base = nullptr;
    const uint32_t* hash = nullptr;
    const Sym* symtab = nullptr;
    const char* strtab = nullptr;
    const uint16_t* versym = nullptr;
    const Verdef* verdef = nullptr;
    uint32_t nsym = 0;
};

// vdsoInitFromSysinfoEhdr: walk PT_DYNAMIC and keep the table pointers. verdef
// stays nil when DT_VERDEF is absent.
static void go_vdso_init(GoInfo* info, const uint8_t* base) {
    info->base = base;
    const Ehdr* eh = (const Ehdr*)base;
    const Phdr* ph = (const Phdr*)(base + eh->e_phoff);
    const Dyn* dyn = nullptr;
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == PT_DYNAMIC) dyn = (const Dyn*)(base + ph[i].p_offset);
    if (!dyn) return;
    for (const Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_HASH:    info->hash = (const uint32_t*)(base + d->d_un); break;
        case DT_STRTAB:  info->strtab = (const char*)(base + d->d_un); break;
        case DT_SYMTAB:  info->symtab = (const Sym*)(base + d->d_un); break;
        case DT_VERSYM:  info->versym = (const uint16_t*)(base + d->d_un); break;
        case DT_VERDEF:  info->verdef = (const Verdef*)(base + d->d_un); break;
        default: break;
        }
    }
    if (info->hash) info->nsym = info->hash[1];
}

// vdsoFindVersion. The real code has no nil check on verdef: it loads
// def->vd_flags at offset 2. With verdef == nil that is the load from 0x2.
static int32_t go_vdso_find_version(const GoInfo* info, const char* name, uint32_t hash) {
    const Verdef* def = info->verdef;
    for (;;) {
        if (def == nullptr) {
            g_fault_addr = 2;
            return -1;
        }
        if ((def->vd_flags & VER_FLG_BASE) == 0) {
            const Verdaux* aux = (const Verdaux*)((const uint8_t*)def + def->vd_aux);
            if (def->vd_hash == hash && strcmp(info->strtab + aux->vda_name, name) == 0)
                return def->vd_ndx & 0x7fff;
        }
        if (def->vd_next == 0) return -1;
        def = (const Verdef*)((const uint8_t*)def + def->vd_next);
    }
}

// vdsoParseSymbols: take the FUNC/GLOBAL symbols whose version index matches.
static void go_vdso_parse_symbols(const GoInfo* info, int32_t version, uint64_t out[4]) {
    for (uint32_t i = 1; i < info->nsym; i++) {
        const Sym* s = &info->symtab[i];
        uint8_t type = s->st_info & 0xf;
        uint8_t bind = s->st_info >> 4;
        bool func = (type == 2 && bind == 1) || (bind == 2 && type == 0);   // STT_FUNC/GLOBAL or WEAK/NOTYPE
        if (!func) continue;
        if (info->versym && (info->versym[i] & 0x7fff) != version) continue;
        const char* name = info->strtab + s->st_name;
        for (int k = 0; k < 4; k++)
            if (!out[k] && strcmp(name, kSymNames[k]) == 0)
                out[k] = (uint64_t)(info->base + s->st_value);
    }
}

// musl's checkver: find the Verdef for the symbol's version index, compare its name.
static int musl_checkver(const Verdef* def, uint16_t vsym, const char* vername, const char* strtab) {
    vsym &= 0x7fff;
    for (;;) {
        if (!(def->vd_flags & VER_FLG_BASE) && (def->vd_ndx & 0x7fff) == vsym) break;
        if (def->vd_next == 0) return 0;
        def = (const Verdef*)((const uint8_t*)def + def->vd_next);
    }
    const Verdaux* aux = (const Verdaux*)((const uint8_t*)def + def->vd_aux);
    return strcmp(vername, strtab + aux->vda_name) == 0;
}

// musl's __vdsosym: match by name, and check the version when DT_VERSYM is present.
static const void* musl_vdsosym(const uint8_t* base, const char* vername, const char* name) {
    const Ehdr* eh = (const Ehdr*)base;
    const Phdr* ph = (const Phdr*)(base + eh->e_phoff);
    const Dyn* dyn = nullptr;
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == PT_DYNAMIC) dyn = (const Dyn*)(base + ph[i].p_offset);
    if (!dyn) return nullptr;
    const uint32_t* hash = nullptr;
    const char* strtab = nullptr;
    const Sym* symtab = nullptr;
    const uint16_t* versym = nullptr;
    const Verdef* verdef = nullptr;
    for (const Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_HASH:   hash = (const uint32_t*)(base + d->d_un); break;
        case DT_STRTAB: strtab = (const char*)(base + d->d_un); break;
        case DT_SYMTAB: symtab = (const Sym*)(base + d->d_un); break;
        case DT_VERSYM: versym = (const uint16_t*)(base + d->d_un); break;
        case DT_VERDEF: verdef = (const Verdef*)(base + d->d_un); break;
        default: break;
        }
    }
    if (!hash || !strtab || !symtab) return nullptr;
    for (uint32_t i = 0; i < hash[1]; i++) {
        if (!symtab[i].st_value) continue;
        if (strcmp(name, strtab + symtab[i].st_name) != 0) continue;
        if (versym && !musl_checkver(verdef, versym[i], vername, strtab)) continue;
        return base + symtab[i].st_value;
    }
    return nullptr;
}

static void print_verdefs(const uint8_t* base) {
    GoInfo info;
    go_vdso_init(&info, base);
    if (!info.verdef) {
        printf("  no DT_VERDEF\n");
        return;
    }
    const Verdef* d = info.verdef;
    for (;;) {
        const Verdaux* a = (const Verdaux*)((const uint8_t*)d + d->vd_aux);
        printf("  Verdef ndx=%u flags=0x%x hash=0x%08x name=\"%s\"\n",
               d->vd_ndx, d->vd_flags, d->vd_hash, info.strtab + a->vda_name);
        if (d->vd_next == 0) break;
        d = (const Verdef*)((const uint8_t*)d + d->vd_next);
    }
}

static void print_dynamic(const uint8_t* base) {
    const Ehdr* eh = (const Ehdr*)base;
    const Phdr* ph = (const Phdr*)(base + eh->e_phoff);
    const Dyn* dyn = (const Dyn*)(base + OFF_DYN);
    printf("program headers: PT_DYNAMIC filesz=0x%llx memsz=0x%llx\n",
           (unsigned long long)ph[1].p_filesz, (unsigned long long)ph[1].p_memsz);
    int n = 0;
    for (const Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
        printf("  tag 0x%llx = 0x%llx\n", (unsigned long long)d->d_tag, (unsigned long long)d->d_un);
        n++;
    }
    printf("  tag 0x0 (DT_NULL) is entry %d\n", n);
}

static int run(bool old) {
    uint8_t* base = g_page;
    fill_vdso_page(base);
    if (old) make_old_layout(base);
    printf("page: %s\n", old ? "OLD layout (no version tags in the dynamic array)" : "NEW layout");
    print_dynamic(base);

    if (!old) {
        check_layout();
        check(elf_hash("LINUX_2.6") == 0x3ae75f6u, "elf_hash(\"LINUX_2.6\") == 0x3ae75f6");
        printf("version definitions:\n");
        print_verdefs(base);
        bool names_ok = true;
        const Verdef* v2 = (const Verdef*)(base + OFF_VERDEF_LINUX26);
        const Verdaux* a2 = (const Verdaux*)(base + OFF_VERDAUX_LINUX26);
        if (v2->vd_ndx != 2 || strcmp((const char*)kStrtab + a2->vda_name, "LINUX_2.6") != 0) names_ok = false;
        check(names_ok, "index 2 is named LINUX_2.6 in the string table");
        const uint16_t* vs = (const uint16_t*)(base + OFF_VERSYM);
        bool vs_ok = vs[0] == 0 && vs[1] == 2 && vs[2] == 2 && vs[3] == 2 && vs[4] == 2;
        check(vs_ok, "versym is 0,2,2,2,2 for the null symbol and the four exports");
    }

    // Go: the real order is init, find the version, parse the symbols.
    printf("go runtime port:\n");
    g_fault_addr = 0;
    GoInfo gi;
    go_vdso_init(&gi, base);
    uint64_t go_syms[4] = {0, 0, 0, 0};
    int32_t ver = go_vdso_find_version(&gi, "LINUX_2.6", 0x3ae75f6u);
    if (g_fault_addr) {
        printf("  vdsoFindVersion: load from address 0x%llx (verdef is nil)\n",
               (unsigned long long)g_fault_addr);
        if (old) check(true, "Go port reads a null pointer on the old page (the reported crash)");
        else check(false, "Go port reads a null pointer on the new page");
    } else {
        printf("  vdsoFindVersion(LINUX_2.6) = %d\n", ver);
        go_vdso_parse_symbols(&gi, ver, go_syms);
        for (int k = 0; k < 4; k++) {
            uint64_t want = (uint64_t)(base + kSymOffs[k]);
            printf("  %-22s -> %s\n", kSymNames[k],
                   go_syms[k] ? (go_syms[k] == want ? "found, at the stub" : "found, WRONG address") : "not found");
        }
        check(ver == 2, "Go port: LINUX_2.6 is version index 2");
        check(go_syms[0] == (uint64_t)(base + OFF_CG) && go_syms[1] == (uint64_t)(base + OFF_GTOD),
              "Go port finds __vdso_clock_gettime and __vdso_gettimeofday");
    }

    // musl: __vdsosym(LINUX_2.6, name) for all four names.
    printf("musl port:\n");
    int musl_found = 0;
    bool musl_ok = true;
    for (int k = 0; k < 4; k++) {
        const void* a = musl_vdsosym(base, "LINUX_2.6", kSymNames[k]);
        if (a) musl_found++;
        if (a != (const void*)(base + kSymOffs[k])) musl_ok = false;
        printf("  %-22s -> %s\n", kSymNames[k], a ? "found" : "not found");
    }
    check(musl_found == 4 && musl_ok, "musl port finds all four symbols as LINUX_2.6, at the stubs");

    if (!old) {
        // the version check must bite: a symbol with a version index nobody defines is rejected.
        uint16_t* vs = (uint16_t*)(base + OFF_VERSYM);
        uint16_t saved = vs[1];
        vs[1] = 3;
        const void* miss = musl_vdsosym(base, "LINUX_2.6", "__vdso_clock_gettime");
        GoInfo g2;
        go_vdso_init(&g2, base);
        uint64_t s2[4] = {0, 0, 0, 0};
        go_vdso_parse_symbols(&g2, 2, s2);
        vs[1] = saved;
        check(miss == nullptr && s2[0] == 0, "a symbol with the wrong version index is rejected by both ports");
        check(musl_vdsosym(base, "LINUX_2.6", "__vdso_clock_gettime") != nullptr, "version restored");
    }

    if (!old && gi.nsym) {
        // the page also has to be a page of code that runs: first bytes of each stub.
        check(memcmp(base + OFF_CG, kStubClockGettime, sizeof kStubClockGettime) == 0, "clock stub bytes are in place");
    }

    if (old) {
        // the old-layout switch only exists to show the crash: pass when the Go port reads address 2.
        return g_fault_addr == 2 ? 0 : 1;
    }
    return 0;
}

int main(int argc, char** argv) {
    bool old = false;
    const char* write_path = nullptr;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--old") == 0) old = true;
        else if (strcmp(argv[i], "--write") == 0 && i + 1 < argc) write_path = argv[++i];
        else {
            fprintf(stderr, "usage: vdso_test [--old] [--write FILE]\n");
            return 2;
        }
    }
    int rc = run(old);
    if (write_path) {
        FILE* f = fopen(write_path, "wb");
        if (!f) { perror(write_path); return 2; }
        fwrite(g_page, 1, PAGE_BYTES, f);
        fclose(f);
        printf("wrote %s (%llu bytes)\n", write_path, (unsigned long long)PAGE_BYTES);
    }
    if (old) {
        printf("%s\n", rc == 0 ? "OLD LAYOUT: Go port faults at 0x2 as expected" : "OLD LAYOUT: no fault seen");
        return rc;
    }
    printf("%s (%d failed)\n", g_fails ? "FAILED" : "ALL PASS", g_fails);
    return g_fails ? 1 : 0;
}
