// vdso_page.h: the bytes of the vDSO page that Kurono maps into every process.
//
// build_vdso in src/linux/ld_kurono.cpp allocates the page and calls
// fill_vdso_page. tools/vdso/vdso_test.cpp includes this same header and checks
// the bytes that come out, so the test does not run on a copy of the code.
#ifndef KURONO_LINUX_VDSO_PAGE_H
#define KURONO_LINUX_VDSO_PAGE_H

#include <stdint.h>

namespace vdso_elf {

// ELF64 structures for the parts the page uses. They have natural alignment and
// no padding, so they match the file layout without packing.
struct Ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};
struct Phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};
struct Dyn {
    int64_t  d_tag;
    uint64_t d_un;
};
struct Sym {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
};
// version definition (ELF gABI, Verdef) and its name entry (Verdaux).
struct Verdef {
    uint16_t vd_version;
    uint16_t vd_flags;
    uint16_t vd_ndx;
    uint16_t vd_cnt;
    uint32_t vd_hash;
    uint32_t vd_aux;
    uint32_t vd_next;
};
struct Verdaux {
    uint32_t vda_name;
    uint32_t vda_next;
};

constexpr uint64_t PAGE_BYTES = 4096;
constexpr uint16_t ET_DYN = 3;
constexpr uint16_t EM_X86_64 = 62;
constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t PT_DYNAMIC = 2;
constexpr int64_t DT_NULL = 0;
constexpr int64_t DT_HASH = 4;
constexpr int64_t DT_STRTAB = 5;
constexpr int64_t DT_SYMTAB = 6;
constexpr int64_t DT_STRSZ = 10;
constexpr int64_t DT_SYMENT = 11;
constexpr int64_t DT_VERSYM = 0x6ffffff0;
constexpr int64_t DT_VERDEF = 0x6ffffffc;
constexpr int64_t DT_VERDEFNUM = 0x6ffffffd;
constexpr uint16_t VER_FLG_BASE = 1;
// version index of LINUX_2.6. Every exported symbol carries it in DT_VERSYM.
constexpr uint16_t VER_LINUX26 = 2;

// ELF hash (the classic SysV one), as the dynamic linkers compute it for version
// names and the symbol hash table.
constexpr uint32_t elf_hash(const char* s) {
    uint32_t h = 0;
    while (*s) {
        h = (h << 4) + (uint8_t)*s++;
        uint32_t g = h & 0xf0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}
static_assert(elf_hash("LINUX_2.6") == 0x3ae75f6u, "LINUX_2.6 must hash to the value Go looks for");

// Page layout. the four clock stubs keep their offsets; the nine dynamic entries
// follow them.
constexpr uint64_t OFF_PH          = 0x40;    // two program headers
constexpr uint64_t OFF_CG          = 0x100;   // __vdso_clock_gettime stub
constexpr uint64_t OFF_GTOD        = 0x180;   // __vdso_gettimeofday stub
constexpr uint64_t OFF_TIME        = 0x200;   // __vdso_time stub
constexpr uint64_t OFF_GETCPU      = 0x280;   // __vdso_getcpu stub
constexpr uint64_t OFF_DYN         = 0x300;   // PT_DYNAMIC array, 9 entries
constexpr uint64_t OFF_HASH        = 0x3A0;   // elf hash table
constexpr uint64_t OFF_VERSYM      = 0x3C0;   // one u16 per symbol
constexpr uint64_t OFF_VERDEF      = 0x3D0;   // base Verdef
constexpr uint64_t OFF_VERDAUX_BASE = 0x3E4;  // its Verdaux
constexpr uint64_t OFF_VERDEF_LINUX26 = 0x3EC;   // Verdef for LINUX_2.6
constexpr uint64_t OFF_VERDAUX_LINUX26 = 0x400;  // its Verdaux
constexpr uint64_t OFF_SYM         = 0x410;   // symbol table
constexpr uint64_t OFF_STR         = 0x490;   // string table

constexpr uint64_t NUM_DYN = 9;
constexpr uint64_t NUM_SYM = 5;   // the null symbol and the four exports
constexpr uint64_t DYN_BYTES = NUM_DYN * sizeof(Dyn);
constexpr uint64_t HASH_BYTES = 8 * sizeof(uint32_t);  // nbucket, nchain, bucket[1], chain[5]
constexpr uint64_t VERSYM_BYTES = NUM_SYM * sizeof(uint16_t);

// string table offsets used by the symbols and the version entries.
constexpr uint32_t STR_BASE_NAME = 68;   // "linux-vdso.so.1"
constexpr uint32_t STR_LINUX26 = 84;     // "LINUX_2.6"

// these are four hand-assembled clock readers that seqlock-read the time page at
// 0x7FFFF7FFB000. clock_gettime takes the clock id in rdi and falls back to
// syscall 228 for ids above 7 and cpu time.
inline constexpr uint8_t kStubClockGettime[] = {

        0x48,0x83,0xff,0x07,0x77,0x4a,0x48,0x83,0xff,0x02,0x74,0x44,0x48,0x83,0xff,0x03,
        0x74,0x3e,0x48,0xb8,0x00,0xb0,0xff,0xf7,0xff,0x7f,0x00,0x00,0x44,0x8b,0x18,0x41,
        0xf6,0xc3,0x01,0x75,0xf7,0x4c,0x8d,0x40,0x08,0x48,0x85,0xff,0x74,0x06,0x48,0x83,
        0xff,0x05,0x75,0x04,0x4c,0x8d,0x40,0x18,0x4d,0x8b,0x08,0x4d,0x8b,0x50,0x08,0x8b,
        0x08,0x44,0x39,0xd9,0x75,0xd6,0x4c,0x89,0x0e,0x4c,0x89,0x56,0x08,0x31,0xc0,0xc3,
        0xb8,0xe4,0x00,0x00,0x00,0x0f,0x05,0xc3
    
};
// gettimeofday(rdi=tv,rsi=tz): seqlock-read realtime; tv_usec = nsec/1000.
inline constexpr uint8_t kStubGettimeofday[] = {

        0x48,0xb8,0x00,0xb0,0xff,0xf7,0xff,0x7f,0x00,0x00,0x44,0x8b,0x18,0x41,0xf6,0xc3,
        0x01,0x75,0xf7,0x4c,0x8b,0x48,0x18,0x4c,0x8b,0x50,0x20,0x8b,0x08,0x44,0x39,0xd9,
        0x75,0xe8,0x48,0x85,0xff,0x74,0x15,0x4c,0x89,0x0f,0x4c,0x89,0xd0,0xb9,0xe8,0x03,
        0x00,0x00,0x48,0x31,0xd2,0x48,0xf7,0xf1,0x48,0x89,0x47,0x08,0x31,0xc0,0xc3
    
};
// time(rdi=time_t*): return realtime seconds.
inline constexpr uint8_t kStubTime[] = {

        0x48,0xb8,0x00,0xb0,0xff,0xf7,0xff,0x7f,0x00,0x00,0x4c,0x8b,0x48,0x18,0x48,0x85,
        0xff,0x74,0x03,0x4c,0x89,0x0f,0x4c,0x89,0xc8,0xc3
    
};
// getcpu: keep the syscall fallback (rare; correctness over speed). NR=309.
inline constexpr uint8_t kStubGetcpu[] = {
 0x48,0xC7,0xC0,0x35,0x01,0,0, 0x0F,0x05, 0xC3 
};

// The string table: the null name, the four exported names at offsets 1, 22, 42,
// 54, the base version name at 68 and LINUX_2.6 at 84. sizeof includes the final NUL.
inline constexpr char kStrtab[] =
    "\0__vdso_clock_gettime\0__vdso_gettimeofday\0__vdso_time\0__vdso_getcpu\0"
    "linux-vdso.so.1\0LINUX_2.6";

static inline void vdso_put(uint8_t* dst, const void* src, uint64_t n) {
    const uint8_t* s = (const uint8_t*)src;
    for (uint64_t i = 0; i < n; i++) dst[i] = s[i];
}

static inline void vdso_set_sym(Sym* s, uint32_t name_off, uint64_t value) {
    s->st_name = name_off;
    s->st_info = 0x12;   // GLOBAL|FUNC
    s->st_other = 0;
    s->st_shndx = 1;     // any nonzero value (musl only checks != 0)
    s->st_value = value;
    s->st_size = 0;
}

}  // namespace vdso_elf

// this writes the whole vDSO ELF into the cleared page. the version table is there
// because Go's runtime reads info.verdef without a nil check.
static inline void fill_vdso_page(uint8_t* p) {
    using namespace vdso_elf;
    for (uint64_t i = 0; i < PAGE_BYTES; i++) p[i] = 0;

    p[0] = 0x7F; p[1] = 'E'; p[2] = 'L'; p[3] = 'F';
    p[4] = 2; p[5] = 1; p[6] = 1;            // class=64, data=LSB, ver=1
    Ehdr* eh = (Ehdr*)p;
    eh->e_type = ET_DYN;
    eh->e_machine = EM_X86_64;
    eh->e_version = 1;
    eh->e_entry = 0;
    eh->e_ehsize = sizeof(Ehdr);
    eh->e_phentsize = sizeof(Phdr);
    eh->e_phoff = OFF_PH;
    eh->e_phnum = 2;

    // PT_LOAD covers the whole page (p_offset = p_vaddr = 0, so musl's base is the
    // ehdr address). PT_DYNAMIC covers the whole dynamic array, DT_NULL included.
    Phdr* ph = (Phdr*)(p + OFF_PH);
    ph[0].p_type = PT_LOAD;  ph[0].p_flags = 5;   // R+X
    ph[0].p_offset = 0; ph[0].p_vaddr = 0; ph[0].p_paddr = 0;
    ph[0].p_filesz = PAGE_BYTES; ph[0].p_memsz = PAGE_BYTES; ph[0].p_align = PAGE_BYTES;
    ph[1].p_type = PT_DYNAMIC; ph[1].p_flags = 4;  // R
    ph[1].p_offset = OFF_DYN; ph[1].p_vaddr = OFF_DYN; ph[1].p_paddr = OFF_DYN;
    ph[1].p_filesz = DYN_BYTES; ph[1].p_memsz = DYN_BYTES; ph[1].p_align = 8;

    // the clock stubs read the kernel time page at 0x7FFFF7FFB000 (see kvdso.cpp).
    vdso_put(p + OFF_CG, kStubClockGettime, sizeof kStubClockGettime);
    vdso_put(p + OFF_GTOD, kStubGettimeofday, sizeof kStubGettimeofday);
    vdso_put(p + OFF_TIME, kStubTime, sizeof kStubTime);
    vdso_put(p + OFF_GETCPU, kStubGetcpu, sizeof kStubGetcpu);

    // dynamic section: the tables first, then the version tables.
    Dyn* dyn = (Dyn*)(p + OFF_DYN);
    uint64_t di = 0;
    auto dyn_put = [&](int64_t tag, uint64_t val) { dyn[di].d_tag = tag; dyn[di].d_un = val; di++; };
    dyn_put(DT_HASH, OFF_HASH);
    dyn_put(DT_STRTAB, OFF_STR);
    dyn_put(DT_SYMTAB, OFF_SYM);
    dyn_put(DT_STRSZ, sizeof kStrtab);
    dyn_put(DT_SYMENT, sizeof(Sym));
    dyn_put(DT_VERSYM, OFF_VERSYM);
    dyn_put(DT_VERDEF, OFF_VERDEF);
    dyn_put(DT_VERDEFNUM, 2);
    dyn_put(DT_NULL, 0);

    // elf hash table. musl only reads hashtab[1] (nchain) as the symbol count, but
    // write a well-formed one: nbucket=1, nchain=5, bucket[0]=1, chain[0..4].
    uint32_t* hash = (uint32_t*)(p + OFF_HASH);
    hash[0] = 1;          // nbucket
    hash[1] = NUM_SYM;    // nchain == symbol count (null + 4 funcs)
    hash[2] = 1;          // bucket[0]
    hash[3] = 0; hash[4] = 2; hash[5] = 3; hash[6] = 4; hash[7] = 0;  // chain[]

    vdso_put(p + OFF_STR, kStrtab, sizeof kStrtab);

    // symbol table: sym[0] null, then FUNC/GLOBAL entries at the stub offsets.
    Sym* sym = (Sym*)(p + OFF_SYM);
    vdso_set_sym(&sym[1], 1,  OFF_CG);       // __vdso_clock_gettime
    vdso_set_sym(&sym[2], 22, OFF_GTOD);     // __vdso_gettimeofday
    vdso_set_sym(&sym[3], 42, OFF_TIME);     // __vdso_time
    vdso_set_sym(&sym[4], 54, OFF_GETCPU);   // __vdso_getcpu

    // versym: entry 0 is the null symbol (index 0 = local), every export is LINUX_2.6.
    uint16_t* versym = (uint16_t*)(p + OFF_VERSYM);
    versym[0] = 0;
    for (uint64_t i = 1; i < NUM_SYM; i++) versym[i] = VER_LINUX26;

    // verdef: entry 1 is the base (the object's own name, VER_FLG_BASE), entry 2 is
    // LINUX_2.6. Each Verdef points at its Verdaux through vd_aux (relative to the
    // Verdef) and at the next Verdef through vd_next; the last one has vd_next 0.
    Verdef* base = (Verdef*)(p + OFF_VERDEF);
    base->vd_version = 1;
    base->vd_flags = VER_FLG_BASE;
    base->vd_ndx = 1;
    base->vd_cnt = 1;
    base->vd_hash = elf_hash("linux-vdso.so.1");
    base->vd_aux = (uint32_t)(OFF_VERDAUX_BASE - OFF_VERDEF);
    base->vd_next = (uint32_t)(OFF_VERDEF_LINUX26 - OFF_VERDEF);
    Verdaux* base_aux = (Verdaux*)(p + OFF_VERDAUX_BASE);
    base_aux->vda_name = STR_BASE_NAME;
    base_aux->vda_next = 0;

    Verdef* v26 = (Verdef*)(p + OFF_VERDEF_LINUX26);
    v26->vd_version = 1;
    v26->vd_flags = 0;
    v26->vd_ndx = VER_LINUX26;
    v26->vd_cnt = 1;
    v26->vd_hash = elf_hash("LINUX_2.6");
    v26->vd_aux = (uint32_t)(OFF_VERDAUX_LINUX26 - OFF_VERDEF_LINUX26);
    v26->vd_next = 0;
    Verdaux* v26_aux = (Verdaux*)(p + OFF_VERDAUX_LINUX26);
    v26_aux->vda_name = STR_LINUX26;
    v26_aux->vda_next = 0;
}

#endif  // KURONO_LINUX_VDSO_PAGE_H
