/*
 *  Kurono OS - Standalone EFI Loader
 *
 *  Bypasses GRUB's multiboot2 relocator entirely.  The kernel ELF is
 *  embedded directly in this binary (via objcopy), eliminating filesystem
 *  dependencies.  Memory is allocated with EfiLoaderCode (executable - 
 *  avoids NX page faults on real firmware).  Gets the framebuffer via
 *  GOP, builds a minimal Multiboot2-compatible info structure, calls
 *  ExitBootServices, and jumps directly to the kernel's 64-bit entry.
 */

#include <efi.h>
#include <efilib.h>

/* a start that writes its log (kurono.logname=, or kurono.bootdebug=1) also gets what the loader
 * prints, line by line, in KLOADER.LOG on the volume that holds KURONO.LOG, until the firmware is let
 * go. the screen shows it only with kurono.bootdebug=1: otherwise errors and the recovery menu alone,
 * so nothing is written over the boot picture. */
static EFI_FILE_HANDLE kl_file = NULL;
static int kl_quiet = 0;
static UINTN kl_print(CONST CHAR16 *fmt, ...) {
    static CHAR16 w[600];
    static char a[600];
    va_list ap;
    va_start(ap, fmt);
    UINTN n = VSPrint(w, sizeof(w), fmt, ap);
    va_end(ap);
    if (!kl_quiet || (w[0] == L'E' && w[1] == L'R' && w[2] == L'R') || (w[0] == L'W' && w[1] == L'A' && w[2] == L'R')) Output(w);
    if (kl_file) {
        UINTN k = 0;
        for (; k < 599 && w[k]; k++) a[k] = (w[k] < 0x7F) ? (char)w[k] : '?';
        UINTN len = k;
        uefi_call_wrapper(kl_file->Write, 3, kl_file, &len, a);
        uefi_call_wrapper(kl_file->Flush, 1, kl_file);
    }
    return n;
}
static void kl_open(void) {
    EFI_HANDLE *h = NULL;
    UINTN nh = 0;
    if (EFI_ERROR(uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &FileSystemProtocol, NULL, &nh, &h)) || !h) return;
    for (UINTN i = 0; i < nh && !kl_file; i++) {
        EFI_FILE_IO_INTERFACE *fs = NULL;
        EFI_FILE_HANDLE root = NULL, f = NULL;
        if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, h[i], &FileSystemProtocol, (void **)&fs)) || !fs) continue;
        if (EFI_ERROR(uefi_call_wrapper(fs->OpenVolume, 2, fs, &root)) || !root) continue;
        if (!EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, L"KURONO.LOG", EFI_FILE_MODE_READ, 0)) && f) {
            uefi_call_wrapper(f->Close, 1, f);
            f = NULL;
            if (!EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, L"KLOADER.LOG",
                    EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0)) && f) {
                uefi_call_wrapper(f->SetPosition, 2, f, 0xFFFFFFFFFFFFFFFFULL);   /* add to the end */
                kl_file = f;
            }
        }
        uefi_call_wrapper(root->Close, 1, root);
    }
    uefi_call_wrapper(BS->FreePool, 1, h);
}
static void kl_close(void) {
    if (!kl_file) return;
    uefi_call_wrapper(kl_file->Close, 1, kl_file);
    kl_file = NULL;
}
#define Print kl_print

#ifndef KURONO_EFI_CMDLINE
/* boot straight to the desktop on baremetal efi, as the grub multiboot2 path does
    * with kurono.autologin=1. without this flag the kernel does not autologin and lands on
    * the lockscreen or first boot wizard. the leading "efi" marker is harmless, no kernel
    * token matches it, and it keeps efi boots easy to spot in the cmdline echo and logs. */
#define KURONO_EFI_CMDLINE "efi kurono.autologin=1"
#endif

/* ELF64 structures (minimal, self-contained) */

typedef struct {
    unsigned char e_ident[16];
    UINT16 e_type, e_machine;
    UINT32 e_version;
    UINT64 e_entry, e_phoff, e_shoff;
    UINT32 e_flags;
    UINT16 e_ehsize, e_phentsize, e_phnum;
    UINT16 e_shentsize, e_shnum, e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    UINT32 p_type, p_flags;
    UINT64 p_offset, p_vaddr, p_paddr;
    UINT64 p_filesz, p_memsz, p_align;
} Elf64_Phdr;

#define PT_LOAD  1
#define ELF_MAGIC 0x464C457FU  /* "\x7FELF" as little-endian u32 */

/* Multiboot2-compatible structures for the kernel */

#define MB2_MAGIC_BOOT  0x36d76289U

#pragma pack(1)
struct mb2_info {
    UINT32 total_size;
    UINT32 reserved;
};
struct mb2_tag_hdr {
    UINT32 type;
    UINT32 size;
};
struct mb2_tag_fb {
    UINT32 type;          /* 8 */
    UINT32 size;
    UINT64 fb_addr;
    UINT32 pitch;
    UINT32 width;
    UINT32 height;
    UINT8  bpp;
    UINT8  fb_type;       /* 1 = RGB direct */
    UINT8  reserved;
    UINT8  pad;
    UINT8  red_pos, red_mask;
    UINT8  green_pos, green_mask;
    UINT8  blue_pos, blue_mask;
};
struct mb2_tag_cmdline {
    UINT32 type;          /* 1 */
    UINT32 size;
    char   string[256];   /* boot cmdline, e.g. "efi kurono.autologin=1" + boot entry args */
};
struct mb2_tag_mmap_entry {
    UINT64 addr;
    UINT64 len;
    UINT32 type;          /* 1=RAM,2=reserved,3=ACPI,4=NVS,5=bad */
    UINT32 reserved;
};
struct mb2_tag_mmap {
    UINT32 type;          /* 6 */
    UINT32 size;
    UINT32 entry_size;
    UINT32 entry_version;
    /* entries follow */
};
#pragma pack()

#define HB_PML4       0x0000
#define HB_PDPT       0x1000
#define HB_INFO       0x2000
#define HB_INFO_SIZE  0x4000          /* 16 KiB, as the old static buffer */
#define HB_SEGS       0x6000          /* struct hb_seg[HB_MAX_SEGS] */
#define HB_MAX_SEGS   32
#define HB_MSG        0x6800          /* serial line the trampoline prints after the copy */
#define HB_CODE       0x7000          /* the trampoline, at most 4 KiB */
#define HB_STACK_TOP  0xC000          /* 16 KiB stack below it */
#define HB_PAGES      12
#define HB_MAP_TOP    (512ULL << 30)  /* what the page tables identity-map */

struct hb_seg { UINT64 dst, src, filesz, memsz; };

static UINT8 *hb;                     /* the block, NULL until allocated */
static UINT8 *boot_info_buf;          /* hb + HB_INFO */
static UINT64 hb_nseg;                /* entries in the segment list */

/* the trampoline: position independent, no memory but the block, the source
 * and the destination. sysv: rdi = segment list, rsi = count, rdx = mb2 info
 * (low 32 bits), rcx = kernel entry, r8 = new stack top, r9 = NUL-terminated
 * serial line (or 0). it never returns. what it does is what the old loader did
 * inline: copy p_filesz, zero up to p_memsz, then EAX = mb2 magic, EBX = info,
 * jmp entry. */
extern UINT8 kurono_tramp_start[] __attribute__((visibility("hidden")));
extern UINT8 kurono_tramp_end[] __attribute__((visibility("hidden")));
__asm__(
    ".pushsection .text\n"
    ".balign 16\n"
    ".globl kurono_tramp_start\n"
    ".hidden kurono_tramp_start\n"
    "kurono_tramp_start:\n"
    "    cli\n"
    "    cld\n"
    "    mov %r8, %rsp\n"
    "    mov %rcx, %r12\n"            /* entry */
    "    mov %rdx, %r13\n"            /* info */
    "    mov %rdi, %r10\n"            /* segment list */
    "    mov %rsi, %r11\n"            /* count */
    "1:  test %r11, %r11\n"
    "    jz 2f\n"
    "    mov 0(%r10), %rdi\n"
    "    mov 8(%r10), %rsi\n"
    "    mov 16(%r10), %rcx\n"
    "    rep movsb\n"                 /* rdi ends at dst + filesz */
    "    mov 24(%r10), %rcx\n"
    "    sub 16(%r10), %rcx\n"
    "    xor %eax, %eax\n"
    "    rep stosb\n"                 /* .bss */
    "    add $32, %r10\n"
    "    dec %r11\n"
    "    jmp 1b\n"
    "2:  test %r9, %r9\n"
    "    jz 4f\n"
    "3:  movb (%r9), %bl\n"
    "    test %bl, %bl\n"
    "    jz 4f\n"
    "    mov $0x3FD, %dx\n"
    "5:  inb %dx, %al\n"
    "    test $0x20, %al\n"
    "    jz 5b\n"
    "    mov $0x3F8, %dx\n"
    "    mov %bl, %al\n"
    "    outb %al, %dx\n"
    "    inc %r9\n"
    "    jmp 3b\n"
    "4:  mov %r13d, %ebx\n"
    "    mov $0x36d76289, %eax\n"
    "    jmp *%r12\n"
    ".globl kurono_tramp_end\n"
    ".hidden kurono_tramp_end\n"
    "kurono_tramp_end:\n"
    ".popsection\n");

typedef void (*hb_tramp_fn)(UINT64 segs, UINT64 n, UINT64 info, UINT64 entry,
                            UINT64 rsp, UINT64 msg) __attribute__((sysv_abi, noreturn));

/* Kernel source: embedded (default) or a file on the boot volume
 * When KURONO_EFI_KERNEL_FILE is defined (a wide path, e.g.
 * L"\\boot\\kurono_base.elf") the loader reads the kernel from that file
 * through EFI Simple File System instead of the objcopy-embedded blob. The
 * ISO build uses this so each kernel is stored once (as a file) instead of
 * being copied into every loader image; the installed system's loader keeps
 * the embedded kernel. The file buffer is placed clear of the kernel's own
 * load range below the 512 GiB identity map, so steps 2b/2c/6 (move clear,
 * hand-off block, segment checks) see it exactly like the embedded image.
 * */
#ifdef KURONO_EFI_KERNEL_FILE
static const CHAR16 kern_file[] = KURONO_EFI_KERNEL_FILE;
#ifdef KURONO_EFI_MODULE_FILE
/* setup loader only: the base kernel it hands to the installer kernel as an MB2
    * module, so the installer does not embed a second copy of it. */
static const CHAR16 mod_file[] = KURONO_EFI_MODULE_FILE;
static UINT64 g_mod_start = 0, g_mod_end = 0;
static UINT64 g_wall_start = 0, g_wall_end = 0;
#endif

/* open a path on a volume root for reading; NULL on failure. */
static EFI_FILE_HANDLE kf_open(EFI_FILE_HANDLE root, const CHAR16 *path) {
    EFI_FILE_HANDLE f = NULL;
    if (!root || !path) return NULL;
    if (EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, (CHAR16 *)path,
                                    EFI_FILE_MODE_READ, 0)))
        return NULL;
    return f;
}

/* read exactly n bytes at the current position; returns the bytes read. */
static UINTN kf_read(EFI_FILE_HANDLE f, void *buf, UINTN n) {
    UINT8 *p = (UINT8 *)buf;
    UINTN got = 0;
    while (got < n) {
        UINTN chunk = n - got;
        EFI_STATUS st = uefi_call_wrapper(f->Read, 3, f, &chunk, p + got);
        if (EFI_ERROR(st) || chunk == 0) break;
        got += chunk;
    }
    return got;
}

/* the shared-ESP loader is pinned to one partition: the installer patches its
 * unique GPT guid into this slot (see installer_disk.cpp WriteSharedLoader), so
 * the kernel file is looked for on that volume first and nowhere else when the
 * slot is set. The marker keeps the slot findable in the built image; the 16
 * bytes after it are zero until an install writes a guid there. both are
 * immutable .rodata, so a loader on the KURONO partition itself reads the
 * zeroed slot and keeps today's search every volume. */
static const UINT8 kesp_slot[24] = {
    'K','U','R','G','U','I','D','!', 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0
};

/* the partition guid a volume reports, if its device can: 0 when it cannot. */
static int kesp_dev_guid(EFI_HANDLE dev, UINT8 out[16]) {
    EFI_GUID *dp = NULL;
    if (!dev || EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, dev,
                                            &DevicePathProtocol, (void **)&dp)) || !dp)
        return 0;
    const UINT8 *p = (const UINT8 *)dp;
    for (int guard = 0; guard < 64; guard++) {
        UINT8 t = p[0], sub = p[1];
        UINT16 len = (UINT16)(p[2] | (p[3] << 8));
        if (len < 4) break;
        if (t == 0x7F) break;                    /* end of the device path */
        if (t == 0x04 && sub == 0x01 && len >= 42) {
            /* a HardDrive node: num(4) start(8) size(8) then the 16-byte
                            * partition signature at +24. */
            for (int k = 0; k < 16; k++) out[k] = p[24 + k];
            return 1;
        }
        p += len;
    }
    return 0;
}

static int kesp_slot_set(const UINT8 g[16]) {
    for (int i = 0; i < 16; i++) if (g[i]) return 1;
    return 0;
}

/* the volume that holds pinned_g: 1 and its FileSystemProtocol handle in *out.
 * firmware that reports no partition guid on a handle simply does not match. */
static int kesp_volume_for_guid(const UINT8 pinned[16], EFI_HANDLE *out) {
    EFI_HANDLE *hs = NULL;
    UINTN count = 0;
    if (EFI_ERROR(uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol,
                                    &FileSystemProtocol, NULL, &count, &hs)) || !hs)
        return 0;
    int hit = 0;
    for (UINTN i = 0; i < count && !hit; i++) {
        UINT8 g[16];
        if (!kesp_dev_guid(hs[i], g)) continue;
        int same = 1;
        for (int k = 0; k < 16; k++) if (g[k] != pinned[k]) { same = 0; break; }
        if (same) { *out = hs[i]; hit = 1; }
    }
    uefi_call_wrapper(BS->FreePool, 1, hs);
    return hit;
}

/* find the kernel file and its size. The loader's own volume is tried first
 * (firmware runs us from it), then every FileSystemProtocol handle: a chained
 * slot may hand us a device with no filesystem protocol. A loader whose guid
 * slot is set looks only on that one volume. Returns 1 with an open handle +
 * size on success. */
static int kf_find(EFI_HANDLE image, const CHAR16 *path,
                   EFI_FILE_HANDLE *out, UINTN *out_size) {
    EFI_LOADED_IMAGE *li = NULL;
    EFI_HANDLE dev = NULL;
    EFI_HANDLE tries[64];
    UINTN ntries = 0, t;
    if (!EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, image,
                                     &LoadedImageProtocol, (void **)&li)) && li)
        dev = li->DeviceHandle;
    int pinned = kesp_slot_set(kesp_slot + 8);
    if (pinned) {
        EFI_HANDLE pin = NULL;
        if (!kesp_volume_for_guid(kesp_slot + 8, &pin)) {
            Print(L"ERR: the pinned KURONO partition (%g) is not present\r\n",
                  (EFI_GUID *)(kesp_slot + 8));
            return 0;
        }
        tries[ntries++] = pin;
    } else if (dev) {
        tries[ntries++] = dev;
    }
    EFI_HANDLE *hs = NULL;
    UINTN count = 0;
    /* every volume too, not only when there is no DeviceHandle: a chained
     * loader can be handed a device whose handle is not the volume that holds
     * the kernel file (or that carries no filesystem at all), and stopping
     * there made an installed loader report "not found on any volume". the
     * pinned case above stays limited to its one partition. */
    if (!pinned &&
        !EFI_ERROR(uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol,
                                     &FileSystemProtocol, NULL, &count, &hs)) && hs) {
        for (UINTN i = 0; i < count && ntries < 64; i++) {
            int dup = 0;
            for (UINTN k = 0; k < ntries; k++) if (tries[k] == hs[i]) dup = 1;
            if (!dup) tries[ntries++] = hs[i];
        }
    }
    int found = 0;
    for (t = 0; t < ntries && !found; t++) {
        EFI_FILE_IO_INTERFACE *fs = NULL;
        EFI_FILE_HANDLE root = NULL, f = NULL;
        if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, tries[t],
                                        &FileSystemProtocol, (void **)&fs)) || !fs)
            continue;
        if (EFI_ERROR(uefi_call_wrapper(fs->OpenVolume, 2, fs, &root)) || !root)
            continue;
        f = kf_open(root, path);
        if (!f) { uefi_call_wrapper(root->Close, 1, root); continue; }
        EFI_FILE_INFO *info = LibFileInfo(f);
        UINTN sz = info ? (UINTN)info->FileSize : 0;
        if (info) uefi_call_wrapper(BS->FreePool, 1, info);
        uefi_call_wrapper(root->Close, 1, root);
        if (!sz) { uefi_call_wrapper(f->Close, 1, f); continue; }
        *out = f;
        *out_size = sz;
        found = 1;
    }
    if (hs) uefi_call_wrapper(BS->FreePool, 1, hs);
    return found;
}
#else
/* Embedded kernel binary (linked via objcopy) */
extern UINT8 _binary_kurono_elf_start[];
extern UINT8 _binary_kurono_elf_end[];
#endif

/* Helpers */

static void serial_out(UINT16 port, UINT8 val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static UINT8 serial_in(UINT16 port) {
    UINT8 val;
    __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

static void serial_char(char c) {
    while (!(serial_in(0x3FD) & 0x20)) {}
    serial_out(0x3F8, (UINT8)c);
}

static void serial_str(const char *s) {
    while (*s) serial_char(*s++);
}

static void serial_hex(UINT64 val) {
    for (int i = 60; i >= 0; i -= 4) {
        int nib = (int)((val >> i) & 0xF);
        serial_char((char)(nib < 10 ? '0' + nib : 'A' + nib - 10));
    }
}

static UINTN ascii_len(const char *s) {
    UINTN n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

/* the final cmdline: KURONO_EFI_CMDLINE, then whatever the boot manager passed
 * as load options (opencore Misc->Entries "Arguments"). lets a bare-metal boot
 * flip kernel flags from the opencore config without rebuilding the loader.
 * non-ascii chars are dropped; total length is capped to fit the mb2 tag. */
/* the command line buffer holds 768 bytes. The built-in flags take about 200 of them,
    * and kflags_append adds up to 1 KB of KFLAGS.TXT, which is cut at the end. */
static char efi_cmdline[768];

static const char *build_cmdline(EFI_HANDLE image) {
    const char *base = KURONO_EFI_CMDLINE;
    UINTN n = 0;
    while (base[n] && n < sizeof(efi_cmdline) - 1) { efi_cmdline[n] = base[n]; n++; }
    efi_cmdline[n] = 0;

    EFI_LOADED_IMAGE *li = NULL;
    EFI_STATUS st = uefi_call_wrapper(BS->HandleProtocol, 3, image,
                                      &LoadedImageProtocol, (void **)&li);
    if (EFI_ERROR(st) || !li || !li->LoadOptions || li->LoadOptionsSize < 2)
        return efi_cmdline;
    CHAR16 *opt = (CHAR16 *)li->LoadOptions;
    UINTN chars = li->LoadOptionsSize / 2;
    if (n < sizeof(efi_cmdline) - 1) efi_cmdline[n++] = ' ';
    for (UINTN i = 0; i < chars && opt[i] && n < sizeof(efi_cmdline) - 1; i++) {
        CHAR16 c = opt[i];
        if (c >= 0x20 && c < 0x7F) efi_cmdline[n++] = (char)c;
        else if (c == '\t') efi_cmdline[n++] = ' ';
    }
    efi_cmdline[n] = 0;
    return efi_cmdline;
}

/* before anything else the loader reads KBOOT.CFG (512 bytes, layout in src/system/bootcfg.h)
    * on whichever volume has one, the KURONO partition.
    * The read-only opencore disk never has it and is never opened for write successfully.
    * It decides between recovery (asked once, two boots in a row that never reached the
    * desktop, or R / F8 held at power-on), a safe start, or which kernel slot to run (a
    * staged trial once, the default, or the previous one once). A slot is another kurono
    * EFI in the KURONO root, chainloaded with "kurono.boot.chained=1" so it skips all of
    * this. With no KBOOT.CFG only the key check and KFLAGS.TXT run. */
static EFI_FILE_HANDLE kb_file = NULL;
static EFI_HANDLE      kb_dev = NULL;
static UINT8           kb_buf[512];
static EFI_FILE_HANDLE kb_root = NULL;

static UINT32 kb_rd32(const UINT8 *p) { return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24); }
static void kb_wr32(UINT8 *p, UINT32 v) { p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); p[2] = (UINT8)(v >> 16); p[3] = (UINT8)(v >> 24); }
static UINT32 kb_fnv(const UINT8 *p, UINTN n) {
    UINT32 h = 2166136261u;
    for (UINTN i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static int cmd_has(const char *tok) {
    UINTN tl = ascii_len(tok);
    for (UINTN i = 0; efi_cmdline[i]; i++) {
        if (i && efi_cmdline[i - 1] != ' ') continue;
        UINTN k = 0;
        while (k < tl && efi_cmdline[i + k] == tok[k]) k++;
        if (k == tl && (efi_cmdline[i + k] == ' ' || efi_cmdline[i + k] == 0)) return 1;
    }
    return 0;
}

static void cmd_append(const char *tok) {
    UINTN n = ascii_len(efi_cmdline), tl = ascii_len(tok);
    if (n + 1 + tl >= sizeof(efi_cmdline)) return;
    efi_cmdline[n++] = ' ';
    for (UINTN i = 0; i < tl; i++) efi_cmdline[n++] = tok[i];
    efi_cmdline[n] = 0;
}

/* the firmware can hand over a small mode (800x600 after a boot menu) on a big panel.
 * take the panel's own size from its edid; without an edid only leave a mode below
 * 1024x768, for the largest one up to 1920x1200. a mode that is already right is not touched.
 * kurono.gop=keep turns it off, kurono.gop.test=1 starts from 800x600. */
static int gop_edid_size(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, UINT32 *w, UINT32 *h) {
    /* the console's gop can be a virtual one with no edid on its handle: walk the handles
     * that carry an edid. the one drawing to the same memory wins, a single one is enough,
     * two different panels with no match say nothing. */
    EFI_GUID gg = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    EFI_GUID ids[2] = { EFI_EDID_ACTIVE_PROTOCOL_GUID, EFI_EDID_DISCOVERED_PROTOCOL_GUID };
    for (int k = 0; k < 2; k++) {
        EFI_HANDLE *hb = NULL;
        UINTN n = 0;
        int seen = 0, match = 0;
        if (EFI_ERROR(uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &ids[k], NULL, &n, &hb)) || !hb) continue;
        for (UINTN i = 0; i < n && !match; i++) {
            EFI_EDID_ACTIVE_PROTOCOL *e = NULL;   /* both protocols have the same layout */
            EFI_GRAPHICS_OUTPUT_PROTOCOL *g = NULL;
            if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, hb[i], &ids[k], (void **)&e)) ||
                !e || !e->Edid || e->SizeOfEdid < 128) continue;
            const UINT8 *d = e->Edid + 54;        /* the first detailed timing: the preferred mode */
            if (!(d[0] | d[1])) continue;
            UINT32 pw = d[2] | ((UINT32)(d[4] >> 4) << 8), ph = d[5] | ((UINT32)(d[7] >> 4) << 8);
            if (pw < 640 || ph < 480) continue;
            if (!EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, hb[i], &gg, (void **)&g)) && g &&
                (g == gop || (g->Mode && g->Mode->FrameBufferBase &&
                              g->Mode->FrameBufferBase == gop->Mode->FrameBufferBase))) match = 1;
            if (!seen || match) { *w = pw; *h = ph; }
            seen++;
        }
        uefi_call_wrapper(BS->FreePool, 1, hb);
        if (match || seen == 1) return 1;
        *w = *h = 0;
    }
    return 0;
}

static void gop_pick_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop) {
    if (cmd_has("kurono.gop=keep") || cmd_has("kurono.safe=1") || !gop->Mode || !gop->Mode->Info) return;
    UINT32 old = gop->Mode->Mode, max = gop->Mode->MaxMode, best = old;
    UINT32 bw = 0, bh = 0, ew = 0, eh = 0;
    int test = cmd_has("kurono.gop.test=1");
    for (int pass = test ? 0 : 1; pass < 2; pass++) {
        UINT32 cw = gop->Mode->Info->HorizontalResolution, ch = gop->Mode->Info->VerticalResolution;
        int fmt = (int)gop->Mode->Info->PixelFormat, edid = 0;
        if (pass) {
            edid = gop_edid_size(gop, &ew, &eh);
            serial_str("EFI_LOADER: screen now "); serial_hex(((UINT64)cw << 32) | ch);
            serial_str(edid ? " panel " : " no edid "); serial_hex(((UINT64)ew << 32) | eh); serial_str("\r\n");
            Print(L"GOP: now %dx%d, panel %dx%d, %d modes\r\n", (int)cw, (int)ch, (int)ew, (int)eh, (int)max);
            if (edid ? (cw >= ew && ch >= eh) : (cw >= 1024 && ch >= 768)) return;
            bw = cw; bh = ch; best = gop->Mode->Mode;
        }
        for (UINT32 m = 0; m < max; m++) {
            EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *in = NULL;
            UINTN sz = 0;
            if (EFI_ERROR(uefi_call_wrapper(gop->QueryMode, 4, gop, m, &sz, &in)) || !in) continue;
            UINT32 w = in->HorizontalResolution, h = in->VerticalResolution;
            int f = (int)in->PixelFormat;
            uefi_call_wrapper(BS->FreePool, 1, in);
            if (f > 1 || (fmt <= 1 && f != fmt)) continue;
            if (!pass) { if (w == 800 && h == 600) best = m; continue; }
            if (w > (edid ? ew : 1920) || h > (edid ? eh : 1200)) continue;
            if ((UINT64)w * h > (UINT64)bw * bh) { best = m; bw = w; bh = h; }
        }
        if (best == gop->Mode->Mode) continue;
        EFI_STATUS st = uefi_call_wrapper(gop->SetMode, 2, gop, best);
        if (EFI_ERROR(st) || !gop->Mode->FrameBufferBase) {
            uefi_call_wrapper(gop->SetMode, 2, gop, old);
            Print(L"GOP: mode %d refused, back to %d\r\n", (int)best, (int)old);
            return;
        }
        Print(L"GOP: switched to %dx%d\r\n", (int)gop->Mode->Info->HorizontalResolution,
              (int)gop->Mode->Info->VerticalResolution);
    }
}

/* a live stick has LIVEUSB.TXT in the root of the volume it starts from:
 * tell the kernel to use that stick instead of any disk in the machine. */
static void liveusb_detect(EFI_HANDLE image) {
    EFI_LOADED_IMAGE *li = NULL;
    if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, image, &LoadedImageProtocol, (void **)&li)) || !li || !li->DeviceHandle)
        return;
    EFI_FILE_IO_INTERFACE *fs = NULL;
    EFI_FILE_HANDLE root = NULL, f = NULL;
    if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, li->DeviceHandle, &FileSystemProtocol, (void **)&fs)) || !fs) return;
    if (EFI_ERROR(uefi_call_wrapper(fs->OpenVolume, 2, fs, &root)) || !root) return;
    if (!EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, L"LIVEUSB.TXT", EFI_FILE_MODE_READ, 0)) && f) {
        uefi_call_wrapper(f->Close, 1, f);
        /* the setup on the same stick writes to the machine's disks, a live system never
         * does. the note that chose it (setup_screen.cpp start_installer) is used up. */
        if (!cmd_has("kurono.installer=1")) cmd_append("kurono.liveusb=1");
        f = NULL;
        if (!EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, L"INSTALL.TXT", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) && f)
            uefi_call_wrapper(f->Delete, 1, f);
    }
    uefi_call_wrapper(root->Close, 1, root);
}

/* R or F8 held at power-on: the firmware repeats a held key, so a few polls
 * over ~300 ms see it without blocking a normal boot. */
static int recovery_key_held(void) {
    for (int t = 0; t < 30; t++) {
        EFI_INPUT_KEY key;
        EFI_STATUS st = uefi_call_wrapper(ST->ConIn->ReadKeyStroke, 2, ST->ConIn, &key);
        if (!EFI_ERROR(st)) {
            if (key.UnicodeChar == L'r' || key.UnicodeChar == L'R' || key.ScanCode == SCAN_F8) return 1;
        }
        uefi_call_wrapper(BS->Stall, 1, 10000);
    }
    return 0;
}

static int kboot_open(void) {
    EFI_HANDLE *hs = NULL;
    UINTN count = 0;
    EFI_STATUS st = uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &FileSystemProtocol,
                                      NULL, &count, &hs);
    if (EFI_ERROR(st) || !hs) return 0;
    for (UINTN i = 0; i < count && !kb_file; i++) {
        EFI_FILE_IO_INTERFACE *fs = NULL;
        EFI_FILE_HANDLE root = NULL, f = NULL;
        if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, hs[i], &FileSystemProtocol, (void **)&fs)) || !fs) continue;
        if (EFI_ERROR(uefi_call_wrapper(fs->OpenVolume, 2, fs, &root)) || !root) continue;
        /* open for read only first: a volume without the file is never asked for write access. */
        if (EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, L"KBOOT.CFG", EFI_FILE_MODE_READ, 0)) || !f) {
            uefi_call_wrapper(root->Close, 1, root);
            continue;
        }
        UINTN sz = sizeof(kb_buf);
        st = uefi_call_wrapper(f->Read, 3, f, &sz, kb_buf);
        uefi_call_wrapper(f->Close, 1, f);
        if (EFI_ERROR(st) || sz != sizeof(kb_buf) || kb_rd32(kb_buf) != 0x544F424Bu ||
            kb_rd32(kb_buf + 508) != kb_fnv(kb_buf, 508)) {
            uefi_call_wrapper(root->Close, 1, root);
            continue;
        }
        if (EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, L"KBOOT.CFG",
                                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) || !f) {
            uefi_call_wrapper(root->Close, 1, root);
            continue;
        }
        kb_file = f;
        kb_dev = hs[i];
        /* keep root open: chainloading reads a slot file from it. */
        kb_root = root;
    }
    uefi_call_wrapper(BS->FreePool, 1, hs);
    return kb_file != NULL;
}
static void kboot_write(void) {
    if (!kb_file) return;
    kb_wr32(kb_buf + 508, kb_fnv(kb_buf, 508));
    UINTN sz = sizeof(kb_buf);
    uefi_call_wrapper(kb_file->SetPosition, 2, kb_file, 0);
    EFI_STATUS st = uefi_call_wrapper(kb_file->Write, 3, kb_file, &sz, kb_buf);
    uefi_call_wrapper(kb_file->Flush, 1, kb_file);
    serial_str(EFI_ERROR(st) ? "EFI_LOADER: KBOOT.CFG write FAILED\r\n" : "EFI_LOADER: KBOOT.CFG updated\r\n");
}

/* load a kurono EFI from a volume (dev + its open root) by path and start it
 * with our options plus the chained marker and its slot name. a slot is a root
 * file of the KURONO volume; the recovery copy is a path on its own volume or
 * on the KURONO one. returns only when that failed. */
static void chainload_file(EFI_HANDLE image, EFI_HANDLE dev, EFI_FILE_HANDLE root, const CHAR16 *wpath, const char *slot) {
    if (!root || !wpath || !wpath[0] || !slot || !slot[0]) return;
    EFI_FILE_HANDLE f = NULL;
    if (EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, (CHAR16 *)wpath, EFI_FILE_MODE_READ, 0)) || !f) {
        serial_str("EFI_LOADER: slot file missing\r\n");
        return;
    }
    EFI_FILE_INFO *info = LibFileInfo(f);
    UINTN size = info ? (UINTN)info->FileSize : 0;
    if (info) uefi_call_wrapper(BS->FreePool, 1, info);
    void *buf = NULL;
    if (!size || EFI_ERROR(uefi_call_wrapper(BS->AllocatePool, 3, EfiLoaderData, size, &buf)) || !buf) {
        uefi_call_wrapper(f->Close, 1, f);
        return;
    }
    UINTN got = size;
    EFI_STATUS st = uefi_call_wrapper(f->Read, 3, f, &got, buf);
    uefi_call_wrapper(f->Close, 1, f);
    if (EFI_ERROR(st) || got != size) { uefi_call_wrapper(BS->FreePool, 1, buf); return; }
    EFI_DEVICE_PATH *dp = FileDevicePath(dev, (CHAR16 *)wpath);
    EFI_HANDLE child = NULL;
    st = uefi_call_wrapper(BS->LoadImage, 6, FALSE, image, dp, buf, size, &child);
    if (EFI_ERROR(st) || !child) { serial_str("EFI_LOADER: slot LoadImage failed\r\n"); return; }
    /* the child's options: ours (minus the loader's own fixed prefix, which it
     * adds itself) plus the markers. */
    static CHAR16 opts[820];
    UINTN o = 0;
    const char *base = KURONO_EFI_CMDLINE;
    UINTN bl = ascii_len(base);
    const char *rest = efi_cmdline;
    if (ascii_len(efi_cmdline) >= bl) { rest = efi_cmdline + bl; while (*rest == ' ') rest++; }
    for (UINTN i = 0; rest[i] && o < 720; i++) opts[o++] = (CHAR16)rest[i];
    const char *mark = " kurono.boot.chained=1 kurono.boot.slot=";
    for (UINTN i = 0; mark[i] && o < 780; i++) opts[o++] = (CHAR16)mark[i];
    for (UINTN i = 0; slot[i] && o < 816; i++) opts[o++] = (CHAR16)slot[i];
    opts[o] = 0;
    EFI_LOADED_IMAGE *cli = NULL;
    if (!EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, child, &LoadedImageProtocol, (void **)&cli)) && cli) {
        cli->LoadOptions = opts;
        cli->LoadOptionsSize = (UINT32)((o + 1) * sizeof(CHAR16));
    }
    serial_str("EFI_LOADER: starting slot ");
    serial_str(slot);
    serial_str("\r\n");
    uefi_call_wrapper(BS->StartImage, 3, child, NULL, NULL);
    serial_str("EFI_LOADER: slot returned, booting the embedded kernel\r\n");
}

static void chainload_slot(EFI_HANDLE image, const char *slot) {
    if (!kb_root || !slot || !slot[0]) return;
    CHAR16 path[44];
    UINTN n = 0;
    path[n++] = L'\\';
    for (UINTN i = 0; slot[i] && i < 32; i++) path[n++] = (CHAR16)slot[i];
    path[n] = 0;
    chainload_file(image, kb_dev, kb_root, path, slot);
}

/* the protected recovery kernel copy, in the order of preference: a dedicated
 * recovery partition (FAT volume with \RECOVERY\KURONO.EFI and the marker
 * \RECOVERY\KRECOVERY.TAG), \RECOVERY\KURONO.EFI on the KURONO volume, then
 * the root files KRECOV.EFI + KRECOV.TAG the kernel itself can write. fills the
 * volume, an open root and the path; false when there is none. */
static EFI_HANDLE      rc_dev = NULL;
static EFI_FILE_HANDLE rc_root = NULL;
static const CHAR16   *rc_path = NULL;

static int rc_exists(EFI_FILE_HANDLE root, const CHAR16 *p) {
    EFI_FILE_HANDLE f = NULL;
    if (EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, (CHAR16 *)p, EFI_FILE_MODE_READ, 0)) || !f) return 0;
    uefi_call_wrapper(f->Close, 1, f);
    return 1;
}

static int recovery_copy_find(void) {
    EFI_HANDLE *hs = NULL;
    UINTN count = 0;
    if (!EFI_ERROR(uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &FileSystemProtocol, NULL, &count, &hs)) && hs) {
        for (UINTN i = 0; i < count; i++) {
            EFI_FILE_IO_INTERFACE *fs = NULL;
            EFI_FILE_HANDLE root = NULL;
            if (hs[i] == kb_dev) continue;
            if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, hs[i], &FileSystemProtocol, (void **)&fs)) || !fs) continue;
            if (EFI_ERROR(uefi_call_wrapper(fs->OpenVolume, 2, fs, &root)) || !root) continue;
            if (rc_exists(root, L"\\RECOVERY\\KRECOVERY.TAG") && rc_exists(root, L"\\RECOVERY\\KURONO.EFI")) {
                rc_dev = hs[i]; rc_root = root; rc_path = L"\\RECOVERY\\KURONO.EFI";
                uefi_call_wrapper(BS->FreePool, 1, hs);
                return 1;
            }
            uefi_call_wrapper(root->Close, 1, root);
        }
        uefi_call_wrapper(BS->FreePool, 1, hs);
    }
    if (!kb_root) return 0;
    if (rc_exists(kb_root, L"\\RECOVERY\\KRECOVERY.TAG") && rc_exists(kb_root, L"\\RECOVERY\\KURONO.EFI")) {
        rc_dev = kb_dev; rc_root = kb_root; rc_path = L"\\RECOVERY\\KURONO.EFI";
        return 1;
    }
    if (rc_exists(kb_root, L"\\KRECOV.TAG") && rc_exists(kb_root, L"\\KRECOV.EFI")) {
        rc_dev = kb_dev; rc_root = kb_root; rc_path = L"\\KRECOV.EFI";
        return 1;
    }
    return 0;
}

/* KFLAGS.TXT next to KBOOT.CFG: extra kernel flags, edited from a running
 * kurono with `kos boot flags`. words are added as they are ('#' starts a
 * comment to the end of the line); recovery and a safe start skip the file,
 * so a bad flag cannot lock the machine out (two failed boots end in
 * recovery). a chained slot gets them through its load options. */
static void kflags_append(void) {
    if (!kb_root) return;
    EFI_FILE_HANDLE f = NULL;
    if (EFI_ERROR(uefi_call_wrapper(kb_root->Open, 5, kb_root, &f, L"KFLAGS.TXT", EFI_FILE_MODE_READ, 0)) || !f) return;
    static char kf[1025];
    UINTN sz = sizeof(kf) - 1;
    EFI_STATUS st = uefi_call_wrapper(f->Read, 3, f, &sz, kf);
    uefi_call_wrapper(f->Close, 1, f);
    if (EFI_ERROR(st)) return;
    if (sz > sizeof(kf) - 1) sz = sizeof(kf) - 1;
    kf[sz] = 0;
    char tok[100];
    UINTN i = 0, added = 0;
    while (i < sz && kf[i]) {
        char c = kf[i];
        if (c == '#') { while (i < sz && kf[i] && kf[i] != '\n') i++; continue; }
        if (c <= ' ' || c >= 0x7F) { i++; continue; }
        UINTN t = 0;
        while (i < sz && kf[i] > ' ' && kf[i] < 0x7F && kf[i] != '#') {
            if (t < sizeof(tok) - 1) tok[t++] = kf[i];
            i++;
        }
        tok[t] = 0;
        if (t && !cmd_has(tok)) { cmd_append(tok); added++; }
    }
    if (added) serial_str("EFI_LOADER: KFLAGS.TXT flags added\r\n");
}

/* one-time kernel flags (bit5): append each word of oneshot[] (offset 192,
 * 256 bytes) once, then the caller clears bit5 and the text. */
static void oneshot_append(void) {
    char tok[100];
    UINTN i = 0;
    while (i < 255 && kb_buf[192 + i]) {
        char c = (char)kb_buf[192 + i];
        if (c <= ' ' || c >= 0x7F) { i++; continue; }
        UINTN t = 0;
        while (i < 255 && kb_buf[192 + i] > ' ' && kb_buf[192 + i] < 0x7F) {
            if (t < sizeof(tok) - 1) tok[t++] = (char)kb_buf[192 + i];
            i++;
        }
        tok[t] = 0;
        if (t && !cmd_has(tok)) cmd_append(tok);
    }
    serial_str("EFI_LOADER: one-time flags added\r\n");
}

/* the text menu after two recovery boots that never reached the recovery home
 * screen: plain ConOut / ConIn, no graphics. 1 start normally (also the 30 s
 * default), 2 safe start, 3 previous version, 4 Recovery again, 5 Recovery from
 * the built-in kernel, 6 restart, 7 power off. */
static int recovery_menu(void) {
    kl_quiet = 0;   /* a menu nobody can see is no menu */
    static const CHAR16 *items[7] = {
        L"Start Kurono normally", L"Safe start", L"Start the previous version",
        L"Try Recovery again", L"Recovery from the built-in kernel", L"Restart", L"Power off"
    };
    int sel = 0;
    int redraw = 1;
    int ticks = 0;   /* 100 ms each */
    while (ticks < 300) {
        if (redraw) {
            uefi_call_wrapper(ST->ConOut->SetAttribute, 2, ST->ConOut, EFI_TEXT_ATTR(EFI_LIGHTGRAY, EFI_BLUE));
            uefi_call_wrapper(ST->ConOut->ClearScreen, 1, ST->ConOut);
            Print(L"\r\n  Kurono could not start Recovery.\r\n  Recovery did not reach its home screen twice in a row.\r\n\r\n");
            for (int i = 0; i < 7; i++) {
                if (i == sel) uefi_call_wrapper(ST->ConOut->SetAttribute, 2, ST->ConOut, EFI_TEXT_ATTR(EFI_BLUE, EFI_LIGHTGRAY));
                Print(L"   %d. %s   \r\n", i + 1, items[i]);
                if (i == sel) uefi_call_wrapper(ST->ConOut->SetAttribute, 2, ST->ConOut, EFI_TEXT_ATTR(EFI_LIGHTGRAY, EFI_BLUE));
            }
            Print(L"\r\n  Up/Down and Enter, or a number. Kurono starts normally after 30 seconds.\r\n");
            redraw = 0;
        }
        EFI_INPUT_KEY key;
        if (!EFI_ERROR(uefi_call_wrapper(ST->ConIn->ReadKeyStroke, 2, ST->ConIn, &key))) {
            ticks = 0;
            if (key.ScanCode == SCAN_UP) { sel = (sel + 6) % 7; redraw = 1; }
            else if (key.ScanCode == SCAN_DOWN) { sel = (sel + 1) % 7; redraw = 1; }
            else if (key.UnicodeChar == L'\r' || key.UnicodeChar == L'\n') break;
            else if (key.UnicodeChar >= L'1' && key.UnicodeChar <= L'7') { sel = key.UnicodeChar - L'1'; break; }
            continue;
        }
        uefi_call_wrapper(BS->Stall, 1, 100000);
        ticks++;
    }
    if (ticks >= 300) sel = 0;
    uefi_call_wrapper(ST->ConOut->SetAttribute, 2, ST->ConOut, EFI_TEXT_ATTR(EFI_LIGHTGRAY, EFI_BLACK));
    uefi_call_wrapper(ST->ConOut->ClearScreen, 1, ST->ConOut);
    return sel + 1;
}

/* no KBOOT.CFG (a partition made by hand, or the file was deleted): KFLAGS.TXT still counts. it is
 * looked for on the loader's own volume first, then on the others. */
static int kflags_has(EFI_HANDLE h) {
    EFI_FILE_IO_INTERFACE *fs = NULL;
    EFI_FILE_HANDLE root = NULL, f = NULL;
    if (!h || EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, h, &FileSystemProtocol, (void **)&fs)) || !fs) return 0;
    if (EFI_ERROR(uefi_call_wrapper(fs->OpenVolume, 2, fs, &root)) || !root) return 0;
    if (EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, L"KFLAGS.TXT", EFI_FILE_MODE_READ, 0)) || !f) {
        uefi_call_wrapper(root->Close, 1, root);
        return 0;
    }
    uefi_call_wrapper(f->Close, 1, f);
    kb_root = root;
    return 1;
}

static void kflags_without_kboot(EFI_HANDLE image) {
    if (cmd_has("kurono.safe=1") || cmd_has("kurono.mode=recovery")) return;
    EFI_LOADED_IMAGE *li = NULL;
    int found = 0;
    if (!EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, image, &LoadedImageProtocol, (void **)&li)) && li)
        found = kflags_has(li->DeviceHandle);
    EFI_HANDLE *hs = NULL;
    UINTN count = 0;
    if (!found && !EFI_ERROR(uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &FileSystemProtocol, NULL, &count, &hs)) && hs) {
        for (UINTN i = 0; i < count && !found; i++) found = kflags_has(hs[i]);
        uefi_call_wrapper(BS->FreePool, 1, hs);
    }
    if (found) kflags_append();
}

static void kboot_decide(EFI_HANDLE image) {
    if (cmd_has("kurono.boot.chained=1")) return;   /* a slot we started: no second decision */
    int have = kboot_open();
    int key = recovery_key_held();
    if (!have) {
        if (key) { cmd_append("kurono.mode=recovery"); cmd_append("kurono.recovery.reason=3"); }
        else kflags_without_kboot(image);
        return;
    }
    UINT32 flags = kb_rd32(kb_buf + 12);
    UINT32 tries = kb_rd32(kb_buf + 48);
    UINT32 streak = kb_rd32(kb_buf + 120);
    UINT32 rfails = kb_rd32(kb_buf + 180);
    char trial[32], current[32], previous[32];
    for (int i = 0; i < 31; i++) { trial[i] = (char)kb_buf[52 + i]; current[i] = (char)kb_buf[84 + i]; previous[i] = (char)kb_buf[128 + i]; }
    trial[31] = current[31] = previous[31] = 0;
    UINT32 reason = 0;
    int use_copy = 1;
    if (flags & 1u) {
        UINT32 stored = kb_rd32(kb_buf + 124);
        reason = (stored >= 1 && stored <= 6) ? stored : 1;   /* 0 means asked */
    } else if (flags & 64u) {
        /* the last recovery boot never reached its home screen */
        rfails++;
        kb_wr32(kb_buf + 180, rfails);
        kboot_write();
        if (rfails >= 2) {
            int pick = recovery_menu();
            if (pick == 6) { uefi_call_wrapper(RT->ResetSystem, 4, EfiResetCold, EFI_SUCCESS, 0, NULL); }
            else if (pick == 7) { uefi_call_wrapper(RT->ResetSystem, 4, EfiResetShutdown, EFI_SUCCESS, 0, NULL); }
            else if (pick == 4 || pick == 5) { reason = 5; use_copy = (pick == 4); }
            else {
                /* a normal, safe or previous start: recovery is over */
                flags &= ~(64u | 128u);
                kb_wr32(kb_buf + 180, 0);
                if (pick == 2) flags |= 4u;
                if (pick == 3) flags |= 2u;
            }
        } else reason = 5;
    } else if (streak >= 2) reason = 2;
    else if (key) reason = 3;
    if (reason) {
        flags &= ~1u;
        flags |= 64u;
        flags &= ~128u;
        int copy = use_copy && recovery_copy_find();
        if (copy) flags |= 128u;
        kb_wr32(kb_buf + 12, flags);
        kb_wr32(kb_buf + 120, 0);
        kb_wr32(kb_buf + 124, reason);
        kboot_write();
        char rtok[] = "kurono.recovery.reason=0";
        rtok[sizeof(rtok) - 2] = (char)('0' + reason);
        cmd_append("kurono.mode=recovery");
        cmd_append(rtok);
        if (copy) {
            serial_str("EFI_LOADER: recovery from the protected copy\r\n");
            chainload_file(image, rc_dev, rc_root, rc_path, "RECOVERY");
            /* it did not start: the built-in kernel runs recovery. */
            flags &= ~128u;
            kb_wr32(kb_buf + 12, flags);
            kboot_write();
        }
        return;
    }
    if (flags & 4u) { flags &= ~4u; cmd_append("kurono.safe=1"); }
    else kflags_append();   /* the extra flags, never on a safe start. */
    if (flags & 32u) {
        oneshot_append();   /* once: the flags and the bit go before the write below */
        flags &= ~32u;
        for (int i = 0; i < 256; i++) kb_buf[192 + i] = 0;
    }
    kb_wr32(kb_buf + 120, streak + 1);   /* the desktop clears it again */
    const char *slot = current[0] ? current : 0;
    if (trial[0] && tries > 0) {
        kb_wr32(kb_buf + 48, tries - 1);
        slot = trial;
    } else if (trial[0]) {
        /* the trial had its boot and never confirmed: drop it. */
        flags |= 8u;
        for (int i = 0; i < 32; i++) kb_buf[52 + i] = 0;
    }
    if (flags & 2u) { flags &= ~2u; slot = previous[0] ? previous : 0; }
    kb_wr32(kb_buf + 12, flags);
    kboot_write();
    if (slot && slot[0] && !(slot[0] == 'E' && slot[1] == 'M' && slot[2] == 'B')) chainload_slot(image, slot);
    cmd_append("kurono.boot.slot=EMBEDDED");
}

/* copy a cmdline for DISPLAY with the value of kurono.claude.env replaced by <redacted>:
 * that value carries credentials and must not reach the screen or serial. the real tag
 * given to the kernel is never touched. */
static char redacted_cmdline[sizeof(efi_cmdline) + 32];

static const char *redact_cmdline(const char *in) {
    static const char key[] = "kurono.claude.env=";
    static const char rep[] = "kurono.claude.env=<redacted>";
    UINTN n = 0, klen = sizeof(key) - 1;
    const char *p = in;
    while (*p && n < sizeof(redacted_cmdline) - sizeof(rep)) {
        int at_start = (p == in) || p[-1] == ' ' || p[-1] == '"' || p[-1] == '\'';
        int match = at_start;
        for (UINTN k = 0; match && k < klen; k++) if (p[k] != key[k]) match = 0;
        if (match) {
            char lead = (p != in && (p[-1] == '"' || p[-1] == '\'')) ? p[-1] : 0;
            char quote = lead;
            for (UINTN k = 0; k < sizeof(rep) - 1; k++) redacted_cmdline[n++] = rep[k];
            p += klen;
            if (*p == '"' || *p == '\'') { quote = *p; p++; }
            while (*p) {
                if (quote) { if (*p == quote) break; }
                else if (*p == ' ') break;
                p++;
            }
            continue;
        }
        redacted_cmdline[n++] = *p++;
    }
    redacted_cmdline[n] = 0;
    return redacted_cmdline;
}

/* acpi table-set diagnostics (multiboot2 tag 0x4B41)
    * The kernel takes the rsdp copied before ExitBootServices. Firmware can publish its final
    * table set (with DMAR) later, so the loader snapshots the efi configuration table twice,
    * before and after EBS, analyses both xsdts and hands both to the kernel, which picks one.
    * kurono.acpi.early=1 forces the early one.
    * The layout is mirrored by convert_mb2_to_mb1 in kurono_kernel.cpp. */
struct kacp_set {
    UINT64 rsdp, xsdt;
    UINT32 nent, nssdt;
    UINT64 dmar;
    UINT32 mtype;      /* efi memory type holding the xsdt (0xFFFFFFFF = none) */
    UINT32 nacpi20;    /* acpi 2.0 entries in the configuration table */
};
struct kacp_tag {
    UINT32 type, size;
    UINT32 flags;      /* b0 post-EBS data valid, b1 rsdp address differs, b2 xsdt differs */
    UINT32 pad;
    struct kacp_set old, new_;
    UINT8  new_rsdp[40];
    UINT64 old_list[4], new_list[4];   /* every acpi 2.0 table address, in order */
};
static struct kacp_tag *g_kacp;

static int kacp_guid_is20(UINT8 *vg) {
    static const UINT8 g20[16] = { 0x71,0xe8,0x68,0x88, 0xf1,0xe4, 0xd3,0x11,
                                   0xbc,0x22, 0x00,0x80,0xc7,0x3c,0x88,0x81 };
    for (int i = 0; i < 16; i++) if (vg[i] != g20[i]) return 0;
    return 1;
}

/* walk the root table behind an rsdp: xsdt address, entry count, ssdt count, dmar.
 * bounds-checked, because this reads firmware memory we do not own. */
static void kacp_analyze(UINT8 *rsdp, struct kacp_set *s) {
    s->rsdp = (UINT64)(UINTN)rsdp; s->xsdt = 0; s->nent = 0; s->nssdt = 0;
    s->dmar = 0; s->mtype = 0xFFFFFFFFu;
    if (!rsdp) return;
    UINT64 root = 0; int wide = 0;
    if (rsdp[15] >= 2) { root = *(UINT64 *)(rsdp + 24); wide = root != 0; }
    if (!root) root = *(UINT32 *)(rsdp + 16);
    s->xsdt = root;
    if (!root || root >= (1ULL << 39)) return;
    UINT8 *rt = (UINT8 *)(UINTN)root;
    UINT32 len = *(UINT32 *)(rt + 4);
    if (len < 36 || len > 0x100000) return;
    UINT32 esz = wide ? 8 : 4;
    for (UINT32 off = 36; off + esz <= len; off += esz) {
        UINT64 tp = wide ? *(UINT64 *)(rt + off) : *(UINT32 *)(rt + off);
        s->nent++;
        if (!tp || tp >= (1ULL << 39)) continue;
        UINT8 *t = (UINT8 *)(UINTN)tp;
        if (t[0]=='D' && t[1]=='M' && t[2]=='A' && t[3]=='R') s->dmar = tp;
        if (t[0]=='I' && t[1]=='V' && t[2]=='R' && t[3]=='S') s->dmar = tp;   /* amd's DMAR */
        if (t[0]=='S' && t[1]=='S' && t[2]=='D' && t[3]=='T') s->nssdt++;
    }
}

/* every acpi 2.0 address in the configuration table (first four kept); returns the
 * count and the first/last entries (Linux keeps the LAST one when there are dups). */
static UINT32 kacp_list(EFI_SYSTEM_TABLE *st, UINT64 *list4, UINT8 **first, UINT8 **last) {
    UINT32 n = 0;
    *first = NULL; *last = NULL;
    for (UINTN ti = 0; ti < st->NumberOfTableEntries; ti++) {
        if (!kacp_guid_is20((UINT8 *)&st->ConfigurationTable[ti].VendorGuid)) continue;
        UINT8 *vt = (UINT8 *)st->ConfigurationTable[ti].VendorTable;
        if (n < 4) list4[n] = (UINT64)(UINTN)vt;
        n++;
        if (!*first) *first = vt;
        *last = vt;
    }
    return n;
}

static UINT32 kacp_memtype(EFI_MEMORY_DESCRIPTOR *map, UINTN msz, UINTN dsz, UINT64 a) {
    if (!map || !dsz || !a) return 0xFFFFFFFFu;
    for (UINTN o = 0; o + dsz <= msz; o += dsz) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)map + o);
        if (a >= d->PhysicalStart && a < d->PhysicalStart + d->NumberOfPages * 4096ULL)
            return d->Type;
    }
    return 0xFFFFFFFFu;
}

/* the shared-ESP boot entry
 * A loader installed on another system's EFI partition adds itself to the
 * firmware boot menu, so Kurono starts from the menu without a GRUB hook. Only
 * a loader with a pinned partition guid does this (kesp_slot): the shared one.
 * The installer writes \EFI\KURONO\KBESP.CFG next to the loader with
 * "entry=1", and this appends a Boot#### LoadOption for this very image and
 * appends its number to BootOrder. It never prepends (Kurono is not first,
 * unless first=1) and never duplicates: an entry whose FilePath is ours and
 * whose PartitionSignature is our guid counts as already there. LoadOption
 * attributes: ACTIVE | CATEGORY_APP.
 * Only a file-mode loader can be shared (kesp_slot, kf_open and kf_read live in
 * that half), so the embedded-kernel loaders get a no-op. */
#ifdef KURONO_EFI_KERNEL_FILE

static const EFI_GUID kesp_global_var = {
    0x8BE4DF61u, 0x93CAu, 0x11D2u, { 0xAA,0x0D,0x00,0xE0,0x98,0x03,0x2B,0x8C }
};

typedef EFI_STATUS (__attribute__((ms_abi)) *kesp_setvar_fn)
    (CHAR16 *, EFI_GUID *, UINT32, UINTN, void *);
typedef EFI_STATUS (__attribute__((ms_abi)) *kesp_getvar_fn)
    (CHAR16 *, EFI_GUID *, UINT32 *, UINTN *, void *);
typedef EFI_STATUS (__attribute__((ms_abi)) *kesp_nextvar_fn)
    (UINTN *, CHAR16 *, EFI_GUID *);

/* a LoadOption is attrs(4) + FilePathListLength(2) + a null-terminated CHAR16
 * description (variable length) + the device path; it is filled by hand below. */

#define KESP_ATTR_ACTIVE   0x00000001u
#define KESP_ATTR_APP      0x00000004u   /* LOAD_OPTION_CATEGORY_APP (bits 8..9) */

static UINTN kesp_dp_len(const UINT8 *p) {
    UINTN n = 0;
    /* every node start is the previous one plus its own Length. A fixed step of 4 per turn
        * only gives the right answer for a one-node path. */
    for (int guard = 0; guard < 64; guard++) {
        UINT16 l = (UINT16)(p[n + 2] | (p[n + 3] << 8));
        if (l < 4) return 0;
        n += l;
        if (p[n - l] == 0x7F) return n;
    }
    return 0;
}

/* the file-path node (type MEDIA/FilePath) inside a device path, or NULL. */
static const UINT8 *kesp_file_node(const UINT8 *dp) {
    UINTN off = 0;
    for (int guard = 0; guard < 64; guard++) {
        UINT8 t = dp[off], sub = dp[off + 1];
        UINT16 l = (UINT16)(dp[off + 2] | (dp[off + 3] << 8));
        if (l < 4 || t == 0x7F) return NULL;
        if (t == 0x04 && sub == 0x04) return dp + off;
        off += l;
    }
    return NULL;
}

/* same file path text after the node header: our own entry, whichever device. */
static int kesp_same_file(const UINT8 *a, const UINT8 *b) {
    const UINT8 *fa = kesp_file_node(a), *fb = kesp_file_node(b);
    if (!fa || !fb) return 0;
    UINT16 la = (UINT16)(fa[2] | (fa[3] << 8)), lb = (UINT16)(fb[2] | (fb[3] << 8));
    if (la != lb) return 0;
    for (UINT16 i = 4; i < la; i++) if (fa[i] != fb[i]) return 0;
    return 1;
}

/* the HardDrive node of a device path names our partition guid? */
static int kesp_part_matches(const UINT8 *dp, const UINT8 guid[16]) {
    for (UINTN off = 0; off + 4 <= 1200; ) {
        UINT8 t = dp[off], sub = dp[off + 1];
        UINT16 l = (UINT16)(dp[off + 2] | (dp[off + 3] << 8));
        if (l < 4) return 0;
        if (t == 0x7F) return 0;
        if (t == 0x04 && sub == 0x01 && l >= 42) {
            int same = 1;
            for (int k = 0; k < 16; k++) if (dp[off + 24 + k] != guid[k]) { same = 0; break; }
            if (same) return 1;
        }
        off += l;
    }
    return 0;
}

/* set by kesp_entry_exists: a Boot#### that names our file and partition but whose
    * device path does not resolve (a short-form entry, or one an older build made).
    * kesp_publish rewrites that number instead of adding a second entry. 0xFFFF means none. */
static UINT16 kesp_stale_num;

/* does a Boot#### variable already name our file on our partition? the walk is
 * over BootOrder (the numbers the firmware will actually try) and not over
 * GetNextVariableName: that enumeration was restarted with the global-variable
 * guid on every turn, which stops at the first variable of another guid, so it
 * never saw our own entry. */
static int kesp_entry_exists(EFI_SYSTEM_TABLE *st, const UINT8 *ourdpl,
                             const UINT8 ourguid[16]) {
    kesp_getvar_fn getv = (kesp_getvar_fn)st->RuntimeServices->GetVariable;
    if (!getv) return 0;
    static UINT16 order[128];
    UINTN osz = sizeof(order);
    EFI_GUID og = kesp_global_var;
    UINT32 oattr = 0;
    if (EFI_ERROR(getv(L"BootOrder", &og, &oattr, &osz, order))) return 0;
    UINTN on = osz / sizeof(UINT16);
    static UINT8 data[1024];
    for (UINTN i = 0; i < on; i++) {
        UINT16 v = order[i];
        CHAR16 name[10] = { 'B','o','o','t','0','0','0','0',0,0 };
        static const CHAR16 hexd[] = L"0123456789ABCDEF";
        for (int k = 0; k < 4; k++) name[4 + k] = hexd[(v >> (4 * (3 - k))) & 15];
        UINTN dl = sizeof(data);
        EFI_GUID dg = kesp_global_var;
        UINT32 attr = 0;
        if (EFI_ERROR(getv(name, &dg, &attr, &dl, data)) || dl < 8) continue;
        /* attrs(4) fpl(2) then a null-terminated CHAR16 description of any length */
        UINT16 fpl = (UINT16)(data[4] | (data[5] << 8));
        UINTN o = 6;
        while (o + 1 < dl && !(data[o] == 0 && data[o + 1] == 0)) o += 2;
        if (o + 1 >= dl) continue;
        o += 2;
        if (fpl < 4 || o + fpl > dl) continue;
        const UINT8 *dp = data + o;
        if (!kesp_same_file(dp, ourdpl)) continue;
        if (!kesp_part_matches(dp, ourguid)) continue;
        /* the whole path, not just the file node: an entry whose controller part
         * differs (a short-form HD/File path that the boot manager had to expand,
         * or an entry an older build wrote) would fail on the next power-on. */
        UINTN dl2 = kesp_dp_len(dp), ol2 = kesp_dp_len(ourdpl);
        int same = dl2 != 0 && dl2 == ol2;
        for (UINTN q = 0; same && q < dl2; q++) if (dp[q] != ourdpl[q]) same = 0;
        if (same) return 1;
        /* ours, at another path: remember the number for kesp_publish to rewrite */
        kesp_stale_num = v;
        return 0;
    }
    return 0;
}

/* append our number to BootOrder (or make one). 1 on success. */
static int kesp_bootorder_append(EFI_SYSTEM_TABLE *st, UINT16 num) {
    kesp_getvar_fn getv = (kesp_getvar_fn)st->RuntimeServices->GetVariable;
    kesp_setvar_fn setv = (kesp_setvar_fn)st->RuntimeServices->SetVariable;
    if (!getv || !setv) return 0;
    static UINT16 order[256];
    UINTN sz = sizeof(order);
    EFI_GUID g = kesp_global_var;
    UINT32 attr = 0;
    EFI_STATUS s = getv(L"BootOrder", &g, &attr, &sz, order);
    UINTN n = EFI_ERROR(s) ? 0 : sz / sizeof(UINT16);
    for (UINTN i = 0; i < n; i++) if (order[i] == num) return 1;   /* already listed */
    if (n + 1 > sizeof(order) / sizeof(UINT16)) return 0;
    order[n++] = num;
    g = kesp_global_var;
    return !EFI_ERROR(setv(L"BootOrder", &g, KESP_ATTR_ACTIVE /* NV */ | 0x2 /* BS */ | 0x4 /* RT */,
                            n * sizeof(UINT16), order));
}

static void kesp_publish(EFI_HANDLE image) {
    if (!kesp_slot_set(kesp_slot + 8)) return;   /* not a shared loader */
    EFI_SYSTEM_TABLE *st = ST;
    if (!st || !st->RuntimeServices || !st->RuntimeServices->SetVariable) { serial_str("[kesp] no rt\r\n"); return; }
    EFI_LOADED_IMAGE *li = NULL;
    if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, image,
                                    &LoadedImageProtocol, (void **)&li)) || !li || !li->DeviceHandle) {
        serial_str("[kesp] no loaded image\r\n"); return;
    }
    EFI_DEVICE_PATH *devdp = NULL;
    if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, li->DeviceHandle,
                                    &DevicePathProtocol, (void **)&devdp)) || !devdp) {
        serial_str("[kesp] no device path\r\n"); return;
    }
    /* the ESP this loader lives on: the boot entry's HardDrive node names it.
     * (kesp_slot names the KURONO volume the kernel comes from, a different
     * partition; matching the entry against that never found our own entry.) */
    UINT8 volguid[16];
    if (!kesp_dev_guid(li->DeviceHandle, volguid)) {
        serial_str("[kesp] no partition guid\r\n"); return;
    }

    /* the request the installer wrote next to us, on this same volume */
    EFI_FILE_IO_INTERFACE *fs = NULL;
    EFI_FILE_HANDLE root = NULL;
    if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, li->DeviceHandle,
                                    &FileSystemProtocol, (void **)&fs)) || !fs) {
        serial_str("[kesp] no fs on device handle\r\n"); return;
    }
    if (EFI_ERROR(uefi_call_wrapper(fs->OpenVolume, 2, fs, &root)) || !root) { serial_str("[kesp] no volume\r\n"); return; }
    EFI_FILE_HANDLE cf = kf_open(root, L"\\EFI\\KURONO\\KBESP.CFG");
    if (!cf) { serial_str("[kesp] no KBESP.CFG\r\n"); uefi_call_wrapper(root->Close, 1, root); return; }
    char cfg[128];
    UINTN got = kf_read(cf, cfg, sizeof(cfg));
    uefi_call_wrapper(cf->Close, 1, cf);
    uefi_call_wrapper(root->Close, 1, root);
    int want = 0, first = 0;
    for (UINTN i = 0; i + 6 <= got; i++) {
        if (!want && cfg[i]=='e'&&cfg[i+1]=='n'&&cfg[i+2]=='t'&&cfg[i+3]=='r'&&cfg[i+4]=='y'&&cfg[i+5]=='=')
            want = (i + 6 < got && cfg[i + 6] == '1');
        if (cfg[i]=='f'&&cfg[i+1]=='i'&&cfg[i+2]=='r'&&cfg[i+3]=='s'&&cfg[i+4]=='t'&&cfg[i+5]=='=')
            first = (i + 6 < got && cfg[i + 6] == '1');
    }
    if (!want) { serial_str("[kesp] entry=0\r\n"); return; }

    /* our own device path, then the file path node of the running image. the
     * device handle's path ends with an End node, which must not sit in the
     * middle of the entry: the old build kept it, so the File node came after
     * the end and neither the firmware nor our own matcher could see it. */
    UINTN dlen = kesp_dp_len((const UINT8 *)devdp);
    if (dlen < 4) { serial_str("[kesp] bad device path length\r\n"); return; }
    UINTN base = dlen - 4;                        /* without the End node */
    const UINT8 *fn = li->FilePath ? kesp_file_node((const UINT8 *)li->FilePath) : NULL;
    UINTN flen = fn ? (UINTN)(fn[2] | (fn[3] << 8)) : 0;
    static UINT8 ourdp[1200];
    if (base + (flen ? flen : 64) + 4 > sizeof(ourdp)) {
        serial_str("[kesp] bad device path length\r\n"); return;
    }
    for (UINTN i = 0; i < base; i++) ourdp[i] = ((const UINT8 *)devdp)[i];
    UINTN used = base;
    if (flen) {
        for (UINTN i = 0; i < flen; i++) ourdp[used + i] = fn[i];
        used += flen;
    } else {
        /* the image always lives at \EFI\KURONO\KURONO.EFI */
        static const char p[] = "\\EFI\\KURONO\\KURONO.EFI";
        UINTN sl = 0;
        while (p[sl]) sl++;
        UINTN l = 4 + 2 * (sl + 1);
        ourdp[used] = 0x04; ourdp[used + 1] = 0x04;
        ourdp[used + 2] = (UINT8)l; ourdp[used + 3] = (UINT8)(l >> 8);
        for (UINTN i = 0; i <= sl; i++) { ourdp[used + 4 + i * 2] = (UINT8)p[i]; ourdp[used + 5 + i * 2] = 0; }
        used += l;
    }
    ourdp[used] = 0x7F; ourdp[used + 1] = 0xFF; ourdp[used + 2] = 4; ourdp[used + 3] = 0;
    used += 4;

    kesp_stale_num = 0xFFFF;
    if (kesp_entry_exists(st, ourdp, volguid)) {
        Print(L"Kurono boot entry: already present\r\n");
        return;
    }
    /* the lowest free Boot#### number, or the stale one to rewrite in place */
    UINT16 free_num = kesp_stale_num;
    for (UINT16 num = 0; free_num == 0xFFFF && num < 0x1000; num++) {
        static CHAR16 nm[16];
        static const CHAR16 hexd[] = L"0123456789ABCDEF";
        const char *pfx = "Boot";
        for (int k = 0; k < 4; k++) nm[k] = (CHAR16)pfx[k];
        for (int k = 0; k < 4; k++) nm[4 + k] = hexd[(num >> (4 * (3 - k))) & 15];
        nm[8] = 0;
        UINTN sz = 0;
        EFI_GUID g = kesp_global_var;
        /* a present variable answers this zero-size query with EFI_BUFFER_TOO_SMALL
         * (an error too), so "EFI_ERROR means free" picked Boot0000 and overwrote
         * the firmware's UiApp entry. only EFI_NOT_FOUND is free. */
        EFI_STATUS qs = ((kesp_getvar_fn)st->RuntimeServices->GetVariable)(nm, &g, NULL, &sz, NULL);
        UINT64 code = (UINT64)qs & 0x7FFFFFFFFFFFFFFFULL;
        if (code == 14u) { free_num = num; break; }   /* EFI_NOT_FOUND */
    }
    if (free_num == 0xFFFF) { Print(L"Kurono boot entry: no free Boot#### number\r\n"); return; }

    /* attrs(4) fpl(2), a null-terminated CHAR16 description, then the device path;
     * the description is not a fixed 74 chars (efi_load_option is variable). */
    static UINT8 opt[1400];
    for (UINTN i = 0; i < sizeof(opt); i++) opt[i] = 0;
    UINT32 lattrs = KESP_ATTR_ACTIVE | KESP_ATTR_APP;
    opt[0] = (UINT8)lattrs; opt[1] = (UINT8)(lattrs >> 8);
    opt[2] = (UINT8)(lattrs >> 16); opt[3] = (UINT8)(lattrs >> 24);
    opt[4] = (UINT8)used; opt[5] = (UINT8)(used >> 8);
    static const CHAR16 desc[] = L"Kurono OS";
    UINTN dch = 0;
    while (desc[dch]) dch++;
    for (UINTN k = 0; k <= dch; k++) {
        opt[6 + k * 2] = (UINT8)desc[k];
        opt[7 + k * 2] = (UINT8)(desc[k] >> 8);
    }
    UINTN dbytes = (dch + 1) * 2;
    for (UINTN i = 0; i < used; i++) opt[6 + dbytes + i] = ourdp[i];
    UINTN olen = 6 + dbytes + used;

    static CHAR16 name[16];
    static const CHAR16 hexd[] = L"0123456789ABCDEF";
    name[0]='B'; name[1]='o'; name[2]='o'; name[3]='t';
    for (int k = 0; k < 4; k++) name[4 + k] = hexd[(free_num >> (4 * (3 - k))) & 15];
    name[8] = 0;
    kesp_setvar_fn setv = (kesp_setvar_fn)st->RuntimeServices->SetVariable;
    EFI_GUID g = kesp_global_var;
    if (EFI_ERROR(setv(name, &g, KESP_ATTR_ACTIVE /* NV */ | 0x2 /* BS */ | 0x4 /* RT */, olen, opt))) {
        Print(L"Kurono boot entry: SetVariable failed\r\n");
        return;
    }
    if (!kesp_bootorder_append(st, free_num)) {
        Print(L"Kurono boot entry: BootOrder could not be updated\r\n");
        return;
    }
    Print(L"Kurono boot entry: Boot%04x added\r\n", (UINT32)free_num);
    (void)first;   /* the entry is appended; firmware keeps its own first choice */
}
#else
static void kesp_publish(EFI_HANDLE image) { (void)image; }
#endif

/* EFI Entry Point */

#include "efi_hvkey.h"

EFI_STATUS
EFIAPI
efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
    EFI_STATUS  status;
    UINT8      *elf_buf;
    UINTN       elf_size;
    Elf64_Ehdr *ehdr;
    Elf64_Phdr *phdr;
    UINT64      entry_point;
    int         i;
    const char *mb2_cmdline = KURONO_EFI_CMDLINE;

    InitializeLib(ImageHandle, SystemTable);
    mb2_cmdline = build_cmdline(ImageHandle);
    liveusb_detect(ImageHandle);
    {
        int logs = cmd_has("kurono.bootdebug=1");
        kl_quiet = !logs;
        static const char name[] = "kurono.logname=";
        for (UINTN i = 0; mb2_cmdline[i] && !logs; i++) {
            UINTN k = 0;
            while (name[k] && mb2_cmdline[i + k] == name[k]) k++;
            if (!name[k]) logs = 1;
        }
        if (logs) kl_open();
    }
    kesp_publish(ImageHandle);   /* shared-ESP loader: add the firmware boot entry */
    kboot_decide(ImageHandle);   /* recovery R6 + A/B slots, may not return */

    Print(L"\r\nKurono OS EFI Loader\r\n");
    Print(L"Cmdline: %a\r\n", redact_cmdline(mb2_cmdline));

    /* 1. Kernel source: a file on the boot volume or the embedded blob */
#ifdef KURONO_EFI_KERNEL_FILE
    {
        EFI_FILE_HANDLE kf = NULL;
        UINTN ksz = 0;
        if (!kf_find(ImageHandle, kern_file, &kf, &ksz) || !kf) {
            Print(L"ERR: kernel file %s not found on any volume\r\n", (CHAR16 *)kern_file);
            goto hang;
        }
        elf_size = ksz;
        Print(L"Kernel: %u bytes (file %s)\r\n", (UINT32)elf_size, (CHAR16 *)kern_file);

        /* Read the ELF header first to learn the kernel's load range, so the
         * file buffer is allocated clear of it: step 2b would otherwise copy
         * the whole image, which is a 200+ MB move on a small machine. */
        static UINT8 hdr[4096];
        UINTN hlen = elf_size < sizeof(hdr) ? elf_size : sizeof(hdr);
        UINT64 ks = ~0ULL, ke = 0;
        if (kf_read(kf, hdr, hlen) == hlen && *(UINT32 *)hdr == ELF_MAGIC) {
            Elf64_Ehdr *fh = (Elf64_Ehdr *)hdr;
            if (fh->e_phoff + (UINT64)fh->e_phnum * sizeof(Elf64_Phdr) <= hlen) {
                Elf64_Phdr *fp = (Elf64_Phdr *)(hdr + fh->e_phoff);
                for (i = 0; i < fh->e_phnum; i++, fp++) {
                    if (fp->p_type != PT_LOAD) continue;
                    if (fp->p_paddr < ks) ks = fp->p_paddr;
                    if (fp->p_paddr + fp->p_memsz > ke) ke = fp->p_paddr + fp->p_memsz;
                }
            }
        }
        if (ke <= ks) { ks = 0; ke = 0; }

        /* Below the 512 GiB identity map and clear of [ks,ke). AllocateMaxAddress
         * returns the highest free run, so an allocation that lands in the
         * kernel's range is kept taken and the next try lands lower. */
        UINTN pages = (elf_size + 4095) / 4096;
        UINT8 *img = NULL;
        for (int tries = 0; tries < 16 && !img; tries++) {
            EFI_PHYSICAL_ADDRESS a = (EFI_PHYSICAL_ADDRESS)(HB_MAP_TOP - 1);
            if (EFI_ERROR(uefi_call_wrapper(BS->AllocatePages, 4, AllocateMaxAddress,
                                            EfiLoaderData, pages, &a)))
                break;
            if (ke > ks && a + (UINT64)pages * 4096 > ks && a < ke) continue;
            img = (UINT8 *)(UINTN)a;
        }
        if (!img) {
            /* last resort: any pages; step 2b moves them clear if they overlap. */
            EFI_PHYSICAL_ADDRESS a = 0;
            if (!EFI_ERROR(uefi_call_wrapper(BS->AllocatePages, 4, AllocateAnyPages,
                                             EfiLoaderData, pages, &a)))
                img = (UINT8 *)(UINTN)a;
        }
        if (!img) {
            Print(L"ERR: no memory for the kernel file (%u bytes)\r\n", (UINT32)elf_size);
            uefi_call_wrapper(kf->Close, 1, kf);
            goto hang;
        }
        uefi_call_wrapper(kf->SetPosition, 2, kf, 0);
        UINTN rd = kf_read(kf, img, elf_size);
        uefi_call_wrapper(kf->Close, 1, kf);
        if (rd != elf_size) {
            Print(L"ERR: kernel file short read %u of %u bytes\r\n",
                  (UINT32)rd, (UINT32)elf_size);
            goto hang;
        }
        elf_buf = img;
        Print(L"Kernel image at 0x%lx, clear of load range 0x%lx-0x%lx\r\n",
              (UINT64)(UINTN)img, ks, ke);

#ifdef KURONO_EFI_MODULE_FILE
        /* read the base kernel image the installer writes as \KURONO.ELF and pass it to the
            * kernel as an MB2 module. The MB2 tag holds 32-bit addresses, so the buffer must stay
            * below 4 GB and clear of the installer's load range [ks,ke), which the post-EBS copy
            * fills. An allocation that lands in that range stays taken, so the next one lands
            * lower. The firmware does not hand these pages out again. */
        for (int walls = 0; walls < 2; ++walls) {
            const CHAR16 *path = walls ? L"\\boot\\WALLS.PAK" : mod_file;
            EFI_FILE_HANDLE mf = NULL;
            UINTN msz = 0;
            /* a stick that is a live system too has the same image as \\KURONO.ELF */
            int have = kf_find(ImageHandle, path, &mf, &msz) && mf && msz;
            if (!have && !walls) { mf = NULL; msz = 0; have = kf_find(ImageHandle, L"\\KURONO.ELF", &mf, &msz) && mf && msz; }
            if (!have) {
                if (!walls) Print(L"ERR: module file %s not found on any volume\r\n", (CHAR16 *)path);
            } else if (walls && msz != 1440u * 900 * 3 * 12) {
                uefi_call_wrapper(mf->Close, 1, mf);
            } else {
                UINTN mpages = (msz + 4095) / 4096;
                UINT8 *mbuf = NULL;
                for (int tries = 0; tries < 16 && !mbuf; tries++) {
                    EFI_PHYSICAL_ADDRESS a = 0xFFFFFFFFULL;
                    if (EFI_ERROR(uefi_call_wrapper(BS->AllocatePages, 4, AllocateMaxAddress,
                                                    EfiLoaderData, mpages, &a)))
                        break;
                    if (a + (UINT64)mpages * 4096 > 0x100000000ULL) continue; /* must fit a u32 */
                    if (ke > ks && a + (UINT64)mpages * 4096 > ks && a < ke) continue;
                    mbuf = (UINT8 *)(UINTN)a;
                }
                if (mbuf) {
                    uefi_call_wrapper(mf->SetPosition, 2, mf, 0);
                    UINTN rd = kf_read(mf, mbuf, msz);
                    if (rd == msz) {
                        UINT64 start = (UINT64)(UINTN)mbuf;
                        if (walls) {
                            g_wall_start = start;
                            g_wall_end = start + msz;
                        } else {
                            g_mod_start = start;
                            g_mod_end = start + msz;
                        }
                        Print(L"Module: %u bytes (file %s) at 0x%lx\r\n",
                              (UINT32)msz, (CHAR16 *)path, start);
                    } else {
                        Print(L"ERR: module short read %u of %u bytes\r\n",
                              (UINT32)rd, (UINT32)msz);
                    }
                } else {
                    Print(L"WARN: no memory for module %s (%u bytes)\r\n",
                          (CHAR16 *)path, (UINT32)msz);
                }
                uefi_call_wrapper(mf->Close, 1, mf);
            }
        }
#endif
    }
#else
    elf_buf  = _binary_kurono_elf_start;
    elf_size = (UINTN)(_binary_kurono_elf_end - _binary_kurono_elf_start);
    Print(L"Kernel: %u bytes (embedded)\r\n", elf_size);
#endif

    ehdr = (Elf64_Ehdr *)elf_buf;
    if (*(UINT32 *)ehdr->e_ident != ELF_MAGIC) {
        Print(L"ERR: Not ELF (magic 0x%08x)\r\n",
              *(UINT32 *)ehdr->e_ident);
        goto hang;
    }
    entry_point = ehdr->e_entry;  /* default - will be overridden below */
    Print(L"ELF entry: 0x%lx  PHs: %d\r\n", entry_point, ehdr->e_phnum);

    /* 2b. Move the embedded kernel out of its own way
     *    the setup loader embeds the 370 MB installer kernel, which lands at
     *    0x14000000.. after ExitBootServices. if the firmware placed this
     *    loader image inside that range, the post-EBS copy would read a source
     *    it is overwriting (the check in step 6 refuses that). copy the image
     *    to fresh pages clear of every load segment first; up to 4 tries, the
     *    rejected allocations stay taken so the next one lands elsewhere. */
    {
        Elf64_Phdr *rp = (Elf64_Phdr *)(elf_buf + ehdr->e_phoff);
        UINT64 ks = ~0ULL, ke = 0;
        for (i = 0; i < ehdr->e_phnum; i++, rp++) {
            if (rp->p_type != PT_LOAD) continue;
            if (rp->p_paddr < ks) ks = rp->p_paddr;
            if (rp->p_paddr + rp->p_memsz > ke) ke = rp->p_paddr + rp->p_memsz;
        }
        UINT64 bs = (UINT64)(UINTN)elf_buf, be = bs + elf_size;
        if (ke > ks && be > ks && bs < ke) {
            UINTN pages = (elf_size + 4095) / 4096;
            int moved = 0;
            for (int tries = 0; tries < 4 && !moved; tries++) {
                EFI_PHYSICAL_ADDRESS a = 0;
                if (EFI_ERROR(uefi_call_wrapper(BS->AllocatePages, 4, AllocateAnyPages,
                                                EfiLoaderData, pages, &a)))
                    break;
                if (a + (UINT64)pages * 4096 > ks && a < ke) continue;   /* overlaps too: keep it taken, try again */
                UINT8 *d = (UINT8 *)(UINTN)a;
                UINTN j;
                for (j = 0; j + 8 <= elf_size; j += 8) *(UINT64 *)(d + j) = *(UINT64 *)(elf_buf + j);
                for (; j < elf_size; j++) d[j] = elf_buf[j];
                elf_buf = d;
                ehdr = (Elf64_Ehdr *)elf_buf;
                moved = 1;
                Print(L"Kernel image moved clear of its load range (0x%lx)\r\n", (UINT64)a);
            }
            if (!moved) Print(L"WARN: could not move the kernel image clear of 0x%lx-0x%lx\r\n", ks, ke);
        }

        /* the hand-off block (see HB_*) is below 4 GB and clear of [ks, ke). Top-down below
            * 4 GB is what the firmware usually picks. An allocation that still overlaps stays taken,
            * and the next try lands elsewhere. The page tables and the trampoline are written here,
            * while this is loader data and still writable. They only run after our page tables
            * (NX clear) are in place. */
        EFI_LOADED_IMAGE *li = NULL;
        if (!EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, ImageHandle,
                                         &LoadedImageProtocol, (void **)&li)) && li) {
            UINT64 is = (UINT64)(UINTN)li->ImageBase, ie = is + li->ImageSize;
            Print(L"Loader image 0x%lx-0x%lx%s\r\n", is, ie,
                  (ke > ks && ie > ks && is < ke) ? L" (inside the kernel load range: the trampoline copies)" : L"");
        }
        for (int tries = 0; tries < 8 && !hb; tries++) {
            EFI_PHYSICAL_ADDRESS a = 0xFFFFFFFFULL;
            if (EFI_ERROR(uefi_call_wrapper(BS->AllocatePages, 4, AllocateMaxAddress,
                                            EfiLoaderData, (UINTN)HB_PAGES, &a)))
                break;
            if (a + (UINT64)HB_PAGES * 4096 > ks && a < ke) continue;   /* keep it taken, try again */
            hb = (UINT8 *)(UINTN)a;
        }
        /* every try landed in the kernel range (top-down allocation whose highest
         * free run below 4 GB is inside it): take a run from the memory map by
         * address, the top of the highest free run above ke first, then below ks
         * (low memory last: the kernel uses it early). */
        if (!hb) {
            UINTN msz = 0, mkey, dsz = 0;
            UINT32 dver;
            EFI_MEMORY_DESCRIPTOR *mm = NULL;
            uefi_call_wrapper(BS->GetMemoryMap, 5, &msz, mm, &mkey, &dsz, &dver);
            msz += 4 * dsz;
            if (dsz && !EFI_ERROR(uefi_call_wrapper(BS->AllocatePool, 3, EfiLoaderData, msz, (void **)&mm)) && mm &&
                !EFI_ERROR(uefi_call_wrapper(BS->GetMemoryMap, 5, &msz, mm, &mkey, &dsz, &dver))) {
                UINT64 need = (UINT64)HB_PAGES * 4096;
                UINT64 klo = (ke + 4095) & ~4095ULL;
                for (int pass = 0; pass < 2 && !hb; pass++) {
                    UINT64 tried = 0x100000000ULL;   /* descending: below the last one tried */
                    for (;;) {
                        UINT64 best = 0;
                        for (UINTN o = 0; o + dsz <= msz; o += dsz) {
                            EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mm + o);
                            if (d->Type != EfiConventionalMemory) continue;
                            UINT64 lo = d->PhysicalStart, hi = lo + d->NumberOfPages * 4096ULL;
                            if (hi > 0x100000000ULL) hi = 0x100000000ULL;
                            UINT64 flo = pass == 0 ? (lo > klo ? lo : klo) : lo;
                            if (pass == 1 && hi > ks) hi = ks & ~4095ULL;
                            if (hi <= flo || hi - flo < need) continue;
                            UINT64 c = hi - need;
                            if (c && c < tried && c > best) best = c;
                        }
                        if (!best) break;
                        EFI_PHYSICAL_ADDRESS a = best;
                        if (!EFI_ERROR(uefi_call_wrapper(BS->AllocatePages, 4, AllocateAddress,
                                                         EfiLoaderData, (UINTN)HB_PAGES, &a))) {
                            hb = (UINT8 *)(UINTN)a;
                            break;
                        }
                        tried = best;
                    }
                }
            }
            if (mm) uefi_call_wrapper(BS->FreePool, 1, mm);
        }
        if (!hb) {
            Print(L"ERR: no memory below 4 GB clear of the kernel range 0x%lx-0x%lx for the hand-off block\r\n", ks, ke);
            goto hang;
        }
        {
            UINTN zi;
            UINTN tlen = (UINTN)(kurono_tramp_end - kurono_tramp_start);
            UINT64 *pml4 = (UINT64 *)(hb + HB_PML4), *pdpt = (UINT64 *)(hb + HB_PDPT);
            for (zi = 0; zi < (UINTN)HB_PAGES * 4096; zi++) hb[zi] = 0;
            for (zi = 0; zi < 512; zi++)
                pdpt[zi] = ((UINT64)zi << 30) | 0x83ULL;  /* present|write|PS(1GiB), NX=0 */
            pml4[0] = (UINT64)(UINTN)pdpt | 0x03ULL;      /* present|write */
            if (tlen > HB_STACK_TOP - 0x4000 - HB_CODE) {
                Print(L"ERR: trampoline too large (%u bytes)\r\n", (UINT32)tlen);
                goto hang;
            }
            for (zi = 0; zi < tlen; zi++) hb[HB_CODE + zi] = kurono_tramp_start[zi];
            const char *m = "EFI_LOADER: kernel copied (trampoline)\r\n";
            for (zi = 0; m[zi] && zi < 0x7FF; zi++) hb[HB_MSG + zi] = (UINT8)m[zi];
            boot_info_buf = hb + HB_INFO;
            Print(L"Hand-off block 0x%lx (%d pages)\r\n", (UINT64)(UINTN)hb, HB_PAGES);
        }
    }

    /* 3. Load ELF LOAD segments */
    /*    KEY: allocate as EfiLoaderCode so pages are EXECUTABLE.       */
    /*    This avoids the NX page fault that kills the GRUB relocator   */
    /*    on real firmware.                                              */
    /*    The copy is DEFERRED to after ExitBootServices (step 7b): copying a
     *    non-PIC kernel onto its fixed low phys range while boot services are
     *    live writes through EFI's page tables, which on W^X firmware map
     *    EFI-allocated code pages read-only -> the write faults and the loader
     *    hangs right here (screen froze at "ELF entry" on real hardware). After
     *    ExitBootServices we install our own RWX tables and copy then. */
    phdr = (Elf64_Phdr *)(elf_buf + ehdr->e_phoff);
    for (i = 0; i < ehdr->e_phnum; i++, phdr++) {
        if (phdr->p_type != PT_LOAD) continue;
        Print(L"  SEG 0x%lx  file=%u mem=%u (deferred)\r\n",
              phdr->p_paddr, phdr->p_filesz, phdr->p_memsz);
    }

    /* 4. Find _start_efi64 from the loaded MB2 header */
    /*    Scan for MB2 magic 0xE85250D6 in the loaded kernel, then    */
    /*    parse tags to find type 9 (EFI amd64 entry address).        */
    {
        /* scan the EMBEDDED kernel image (it is NOT copied to 0x100000 until
         * after ExitBootServices now), so look in elf_buf, not at 0x100000. the
         * MB2 header lives near the start of the kernel; 256 KiB is plenty. */
        UINT32 *scan = (UINT32 *)elf_buf;
        UINT32 *scan_end = scan + (0x40000 / 4); /* first 256 KiB of the file */
        for (; scan < scan_end; scan++) {
            if (*scan == 0xE85250D6U) { /* MB2 header magic */
                UINT32 hdr_len = scan[2];
                UINT8 *tp = (UINT8 *)(scan + 4); /* first tag */
                UINT8 *te = (UINT8 *)scan + hdr_len;
                while (tp < te) {
                    UINT16 ttype = *(UINT16 *)tp;
                    UINT32 tsize = *(UINT32 *)(tp + 4);
                    if (ttype == 0) break;          /* end tag */
                    if (ttype == 9 && tsize >= 12) { /* EFI amd64 entry */
                        UINT32 efi64 = *(UINT32 *)(tp + 8);
                        entry_point = (UINT64)efi64;
                        Print(L"EFI64 entry: 0x%lx (MB2 tag 9)\r\n",
                              entry_point);
                    }
                    tp += (tsize + 7) & ~(UINTN)7;  /* align to 8 */
                }
                break;
            }
        }
    }

    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
    EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    UINT64 fb_addr = 0;
    UINT32 fb_width = 0, fb_height = 0, fb_pitch = 0;
    UINT8  fb_bpp = 32;

    status = uefi_call_wrapper(BS->LocateProtocol, 3,
                               &gop_guid, NULL, (void **)&gop);
    if (!EFI_ERROR(status) && gop && gop->Mode) {
        gop_pick_mode(gop);
        fb_addr   = gop->Mode->FrameBufferBase;
        fb_width  = gop->Mode->Info->HorizontalResolution;
        fb_height = gop->Mode->Info->VerticalResolution;
        fb_pitch  = gop->Mode->Info->PixelsPerScanLine * 4;
        Print(L"GOP: %dx%d @ 0x%lx\r\n", fb_width, fb_height, fb_addr);

        /* Draw proof-of-life green bar (4 rows) */
        UINT32 *fb = (UINT32 *)(UINTN)fb_addr;
        for (i = 0; i < (int)(fb_width * 4); i++)
            fb[i] = 0xFF00FF00;  /* green */
    } else {
        Print(L"WARN: No GOP framebuffer\r\n");
    }

    /* 5b. enumerate EVERY gop handle (multi-monitor facts)
     * each handle is logged and passed to the kernel as an MB2 tag 0x4B52
     * (kernel logs it into KURONO.LOG). flags: bit0 has a device path, bit1 is
     * the primary framebuffer, bit2 = distinct, usable extra output. read-only:
     * nothing is drawn or reconfigured here. */
    struct gop_x {
        UINT64 base, size;
        UINT32 w, h, pitch;
        UINT8  fmt, flags, idx, pad;
    } gopx[6];
    int ngopx = 0;
    {
        EFI_HANDLE *hbuf = NULL;
        UINTN hcount = 0;
        EFI_STATUS ls = uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol,
                                          &gop_guid, NULL, &hcount, &hbuf);
        if (EFI_ERROR(ls) || !hbuf) {
            Print(L"GOP enum: LocateHandleBuffer failed (%d)\r\n", (int)(ls & 0xFFFF));
            hcount = 0;
        }
        Print(L"GOP enum: %d handle(s)\r\n", (int)hcount);
        for (UINTN hi = 0; hi < hcount && ngopx < 6; hi++) {
            EFI_GRAPHICS_OUTPUT_PROTOCOL *g = NULL;
            EFI_STATUS hs = uefi_call_wrapper(BS->HandleProtocol, 3, hbuf[hi],
                                              &gop_guid, (void **)&g);
            if (EFI_ERROR(hs) || !g || !g->Mode || !g->Mode->Info) continue;
            void *dp = NULL;
            EFI_STATUS ds = uefi_call_wrapper(BS->HandleProtocol, 3, hbuf[hi],
                                              &DevicePathProtocol, &dp);
            struct gop_x *e = &gopx[ngopx];
            e->base  = g->Mode->FrameBufferBase;
            e->size  = g->Mode->FrameBufferSize;
            e->w     = g->Mode->Info->HorizontalResolution;
            e->h     = g->Mode->Info->VerticalResolution;
            e->pitch = g->Mode->Info->PixelsPerScanLine * 4;
            e->fmt   = (UINT8)g->Mode->Info->PixelFormat;
            e->idx   = (UINT8)hi;
            e->pad   = 0;
            e->flags = (UINT8)((!EFI_ERROR(ds) && dp) ? 1 : 0);
            if (e->base && e->base == fb_addr) e->flags |= 2;
            /* usable extra: has a linear framebuffer in a known 32-bit format and
             * its base differs from every output already accepted */
            int dup = 0;
            for (int k = 0; k < ngopx; k++) if (gopx[k].base == e->base) dup = 1;
            if (!dup && e->base && !(e->flags & 2) && e->fmt <= 1 && e->w >= 640 && e->h >= 480 &&
                e->pitch >= e->w * 4)
                e->flags |= 4;
            Print(L"GOP[%d]: base=0x%lx %dx%d pitch=%d fmt=%d devpath=%d %s%s\r\n",
                  (int)hi, e->base, (int)e->w, (int)e->h, (int)e->pitch, (int)e->fmt,
                  (int)(e->flags & 1), (e->flags & 2) ? L"PRIMARY " : L"",
                  (e->flags & 4) ? L"EXTRA" : L"");
            ngopx++;
        }
    }

    /* 6. Build Multiboot2-compatible info structure */
    {
        UINT8 *p = boot_info_buf;

        /* Header (filled last) */
        struct mb2_info *mbi = (struct mb2_info *)p;
        mbi->reserved = 0;
        p += 8;

        /* Tag 1: command line */
        struct mb2_tag_cmdline *t_cmd = (struct mb2_tag_cmdline *)p;
        UINTN cmd_len = ascii_len(mb2_cmdline);
        t_cmd->type = 1;
        t_cmd->size = (UINT32)(8 + cmd_len + 1);
        /* a plain loop, not gnu-efi CopyMem. gnu-efi 3.0.18 declares CopyMem EFIAPI (ms abi),
            * but this build calls it with the sysv convention, so the arguments land in the wrong
            * registers and nothing is copied. */
        for (UINTN ci = 0; ci < cmd_len; ci++) t_cmd->string[ci] = mb2_cmdline[ci];
        t_cmd->string[cmd_len] = 0;
        p += (t_cmd->size + 7) & ~(UINTN)7;

        /* Tag 12: efi64 system table pointer (marks an efi boot for the kernel) */
        {
            UINT32 *t12 = (UINT32 *)p;
            t12[0] = 12;
            t12[1] = 16;
            *(UINT64 *)(p + 8) = (UINT64)(UINTN)SystemTable;
            p += 16;
        }

        /* Tag 15 / 14: acpi rsdp copied out of the efi configuration table. uefi
         * has no legacy 0xe0000 rsdp, so without this the kernel never finds the
         * madt. prefer the acpi 2.0 entry, fall back to 1.0. plain loops, not
         * gnu-efi CompareGuid/CopyMem (abi mismatch in this build). */
        {
            /* EFI_ACPI_20_TABLE_GUID 8868e871-e4f1-11d3-bc22-0080c73c8881 */
            static const UINT8 g20[16] = { 0x71,0xe8,0x68,0x88, 0xf1,0xe4, 0xd3,0x11,
                                           0xbc,0x22, 0x00,0x80,0xc7,0x3c,0x88,0x81 };
            /* EFI_ACPI_TABLE_GUID eb9d2d30-2d88-11d3-9a16-0090273fc14d */
            static const UINT8 g10[16] = { 0x30,0x2d,0x9d,0xeb, 0x88,0x2d, 0xd3,0x11,
                                           0x9a,0x16, 0x00,0x90,0x27,0x3f,0xc1,0x4d };
            UINT8 *rsdp20 = NULL, *rsdp10 = NULL;
            UINTN nct = SystemTable->NumberOfTableEntries;
            for (UINTN ti = 0; ti < nct; ti++) {
                UINT8 *vg = (UINT8 *)&SystemTable->ConfigurationTable[ti].VendorGuid;
                int m20 = 1, m10 = 1;
                for (int gi = 0; gi < 16; gi++) {
                    if (vg[gi] != g20[gi]) m20 = 0;
                    if (vg[gi] != g10[gi]) m10 = 0;
                }
                if (m20 && !rsdp20) rsdp20 = (UINT8 *)SystemTable->ConfigurationTable[ti].VendorTable;
                if (m10 && !rsdp10) rsdp10 = (UINT8 *)SystemTable->ConfigurationTable[ti].VendorTable;
            }
            UINT8 *rs = rsdp20 ? rsdp20 : rsdp10;
            if (rs) {
                UINTN rlen = 20;
                UINT32 ttype = 14;
                if (rs[15] >= 2) { rlen = 36; ttype = 15; }
                UINT32 *th = (UINT32 *)p;
                th[0] = ttype;
                th[1] = (UINT32)(8 + rlen);
                for (UINTN ri = 0; ri < rlen; ri++) p[8 + ri] = rs[ri];
                p += (8 + rlen + 7) & ~(UINTN)7;
                Print(L"ACPI RSDP at 0x%lx rev %d (mb2 tag %d)\r\n", (UINT64)(UINTN)rs, (int)rs[15], (int)ttype);
            } else {
                Print(L"WARN: no ACPI RSDP in EFI configuration table\r\n");
            }

            /* Tag 0x4B41: both acpi table sets (this one is the pre-EBS snapshot;
             * the post-EBS half is filled in after ExitBootServices). */
            {
                struct kacp_tag *kt = (struct kacp_tag *)p;
                for (UINTN zi = 0; zi < sizeof(*kt); zi++) ((UINT8 *)kt)[zi] = 0;
                kt->type = 0x4B41;
                kt->size = (UINT32)sizeof(*kt);
                UINT8 *f20, *l20;
                UINT32 n20 = kacp_list(SystemTable, kt->old_list, &f20, &l20);
                kacp_analyze(rs, &kt->old);
                kt->old.nacpi20 = n20;
                g_kacp = kt;
                p += (sizeof(*kt) + 7) & ~(UINTN)7;
                Print(L"ACPI pre-EBS: %d acpi2 entries, xsdt 0x%lx, %d tables, %d ssdt, dmar 0x%lx\r\n",
                      (int)n20, kt->old.xsdt, (int)kt->old.nent, (int)kt->old.nssdt, kt->old.dmar);
            }
        }

        /* Tag 0x4B48: the key and the closed record of the hypervisor. the kernel takes the key out
         * of here as its first act (Hyper::Early). */
        hvk_take(cmd_has("kurono.hyper=1"), elf_buf, elf_size, (struct hvk_tag *)p);
        p += (sizeof(struct hvk_tag) + 7) & ~(UINTN)7;

        /* Tag 8: framebuffer */
        if (fb_addr) {
            struct mb2_tag_fb *t_fb = (struct mb2_tag_fb *)p;
            t_fb->type    = 8;
            t_fb->size    = 32;
            t_fb->fb_addr = fb_addr;
            t_fb->pitch   = fb_pitch;
            t_fb->width   = fb_width;
            t_fb->height  = fb_height;
            t_fb->bpp     = fb_bpp;
            t_fb->fb_type = 1;    /* RGB direct */
            t_fb->reserved = 0;
            t_fb->pad     = 0;
            t_fb->red_pos = 16; t_fb->red_mask = 8;
            t_fb->green_pos = 8; t_fb->green_mask = 8;
            t_fb->blue_pos = 0; t_fb->blue_mask = 8;
            p += (t_fb->size + 7) & ~(UINTN)7;
        }

        /* Tag 0x4B52: one per gop handle (see 5b). 40 bytes each. */
        for (int gi = 0; gi < ngopx; gi++) {
            UINT32 *t = (UINT32 *)p;
            t[0] = 0x4B52;
            t[1] = 40;
            *(UINT64 *)(p + 8)  = gopx[gi].base;
            *(UINT64 *)(p + 16) = gopx[gi].size;
            *(UINT32 *)(p + 24) = gopx[gi].w;
            *(UINT32 *)(p + 28) = gopx[gi].h;
            *(UINT32 *)(p + 32) = gopx[gi].pitch;
            p[36] = gopx[gi].fmt;
            p[37] = gopx[gi].flags;
            p[38] = gopx[gi].idx;
            p[39] = 0;
            p += 40;
        }

#ifdef KURONO_EFI_MODULE_FILE
        /* tag 3 is one module, the base kernel image read above. The kernel reserves its pages
            * (the loader leaves them EfiLoaderData/available in the memory map), and the installer
            * writes these bytes as \KURONO.ELF. So the installer kernel does not embed a second copy,
            * and the ISO carries the base kernel once. */
        if (g_wall_end > g_wall_start) {
            /* optional setup wallpaper payload, separate from both kernels */
            UINT32 *tag = (UINT32 *)p;
            tag[0] = 0x4B57;
            tag[1] = 16;
            tag[2] = (UINT32)g_wall_start;
            tag[3] = (UINT32)g_wall_end;
            p += 16;
        }
        if (g_mod_end > g_mod_start) {
            static const char mod_name[] = "KURONO.ELF";
            UINT32 *t3 = (UINT32 *)p;
            t3[0] = 3;                                   /* MB2 tag: module */
            t3[1] = (UINT32)(16 + sizeof(mod_name));
            t3[2] = (UINT32)g_mod_start;
            t3[3] = (UINT32)g_mod_end;
            char *ms = (char *)(p + 16);
            for (UINTN mi = 0; mi < sizeof(mod_name); mi++) ms[mi] = mod_name[mi];
            p += (t3[1] + 7) & ~(UINTN)7;
        }
#endif

        /* Tag 6: memory map - convert EFI memory map to MB2 format */
        {
            UINTN map_size2 = 0, desc_size2;
            UINT32 desc_ver;
            UINTN map_key2;
            EFI_MEMORY_DESCRIPTOR *mmap2 = NULL;

            /* Get memory map size */
            uefi_call_wrapper(BS->GetMemoryMap, 5,
                              &map_size2, mmap2, &map_key2,
                              &desc_size2, &desc_ver);
            map_size2 += 4 * desc_size2;
            uefi_call_wrapper(BS->AllocatePool, 3,
                              EfiLoaderData, map_size2,
                              (void **)&mmap2);
            uefi_call_wrapper(BS->GetMemoryMap, 5,
                              &map_size2, mmap2, &map_key2,
                              &desc_size2, &desc_ver);

            /* the kernel ELF has two load segments: the low 1 MB boot stub (.boot) and the kernel
                *    image at its p_paddr (16 MB). Each segment must lie, on its own, in conventional,
                *    boot-services or loader memory. The unused gap between them only gets a warning.
                *    A segment that overlaps what the copy still needs (the embedded kernel it reads
                *    from, the hand-off block with the page tables, the boot info and the trampoline) is
                *    always refused, since the copy would corrupt it. The loader image and the firmware
                *    stack may overlap, because the trampoline uses neither. A failure here prints a
                *    message and returns to the boot menu, and never copies into firmware memory. */
            {
                Elf64_Phdr *gp = (Elf64_Phdr *)(elf_buf + ehdr->e_phoff);
                UINT64 ks = ~0ULL, ke = 0;
                UINT64 ls = (UINT64)(UINTN)elf_buf, le = ls + elf_size, here;
                UINT64 hs = (UINT64)(UINTN)hb, he = hs + (UINT64)HB_PAGES * 4096;
                __asm__ volatile("mov %%rsp, %0" : "=r"(here));
                int bad = 0, nseg = 0;
                UINT64 gap_lo = 0, gap_hi = 0;
                struct hb_seg *sl = (struct hb_seg *)(hb + HB_SEGS);
                if (le > HB_MAP_TOP) {
                    Print(L"Embedded kernel at %lx-%lx is above the 512 GB the loader maps.\r\n", ls, le);
                    bad = 1;
                }
                for (int g = 0; g < ehdr->e_phnum; g++, gp++) {
                    if (gp->p_type != PT_LOAD) continue;
                    UINT64 seg_lo = gp->p_paddr;
                    UINT64 seg_hi = gp->p_paddr + gp->p_memsz;
                    if (seg_lo < ks) ks = seg_lo;
                    if (seg_hi > ke) ke = seg_hi;
                    /* what the trampoline is handed must be sane: bounded source,
                     * memsz >= filesz, inside the identity map, room in the list. */
                    if (gp->p_memsz < gp->p_filesz || gp->p_offset > elf_size ||
                        gp->p_filesz > elf_size - gp->p_offset || seg_hi < seg_lo ||
                        seg_hi > HB_MAP_TOP || nseg >= HB_MAX_SEGS) {
                        Print(L"Kernel segment %d [%lx-%lx] is malformed or one too many.\r\n",
                              g, seg_lo, seg_hi);
                        bad = 1;
                        continue;
                    }
                    /* a segment must not overlap the copy source or the hand-off block. */
                    if ((le > seg_lo && ls < seg_hi) || (he > seg_lo && hs < seg_hi)) {
                        Print(L"Kernel segment %d [%lx-%lx] overlaps the embedded kernel "
                              L"or the hand-off block.\r\n", g, seg_lo, seg_hi);
                        bad = 1;
                        continue;
                    }
                    if (here >= seg_lo && here < seg_hi)
                        Print(L"note: the firmware stack is inside kernel segment %d (not used by the copy).\r\n", g);
                    sl[nseg].dst = seg_lo;
                    sl[nseg].src = (UINT64)(UINTN)(elf_buf + gp->p_offset);
                    sl[nseg].filesz = gp->p_filesz;
                    sl[nseg].memsz = gp->p_memsz;
                    nseg++;
                    /* first uncovered physical range inside this segment */
                    UINT64 cur = seg_lo, miss_lo = 0, miss_hi = 0;
                    for (UINTN j = 0; j < map_size2 / desc_size2; j++) {
                        EFI_MEMORY_DESCRIPTOR *d =
                            (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mmap2 + j * desc_size2);
                        UINT64 ds = d->PhysicalStart, de = ds + d->NumberOfPages * 4096ULL;
                        if (d->Type != EfiConventionalMemory && d->Type != EfiBootServicesCode &&
                            d->Type != EfiBootServicesData && d->Type != EfiLoaderCode &&
                            d->Type != EfiLoaderData)
                            continue;
                        if (de <= cur || ds >= seg_hi) continue;
                        if (ds > cur && !miss_lo) { miss_lo = cur; miss_hi = ds < seg_hi ? ds : seg_hi; break; }
                        if (de > cur) cur = de < seg_hi ? de : seg_hi;
                        if (cur >= seg_hi) break;
                    }
                    if (cur < seg_hi && !miss_lo) { miss_lo = cur; miss_hi = seg_hi; }
                    if (miss_lo) {
                        Print(L"Kernel segment %d [%lx-%lx]: physical %lx-%lx is not "
                              L"usable ram.\r\n", g, seg_lo, seg_hi, miss_lo, miss_hi);
                        bad = 1;
                    }
                }
                /* the gap between the low stub and the image is not loaded: warn,
                 * do not refuse (a reserved range in the gap is harmless). */
                if (!bad) {
                    UINT64 cur = ks;
                    for (UINTN j = 0; j < map_size2 / desc_size2; j++) {
                        EFI_MEMORY_DESCRIPTOR *d =
                            (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mmap2 + j * desc_size2);
                        UINT64 ds = d->PhysicalStart, de = ds + d->NumberOfPages * 4096ULL;
                        if (d->Type != EfiConventionalMemory && d->Type != EfiBootServicesCode &&
                            d->Type != EfiBootServicesData && d->Type != EfiLoaderCode &&
                            d->Type != EfiLoaderData)
                            continue;
                        if (de <= cur || ds >= ke) continue;
                        if (ds > cur && !gap_lo) { gap_lo = cur; gap_hi = ds < ke ? ds : ke; }
                        if (de > cur) cur = de;
                    }
                    if (gap_lo)
                        Print(L"note: kernel span gap %lx-%lx is not usable ram (not loaded).\r\n",
                              gap_lo, gap_hi);
                }
                if (bad) {
                    Print(L"Refusing to load this build here.\r\n");
                    goto hang;
                }
                hb_nseg = (UINT64)nseg;
            }

            /* the converted map must fit what is left of the fixed boot info buffer
             * (tag header + 24 bytes per entry + the end tag), or it would run off the
             * end of boot_info_buf. */
            {
                UINTN need = 16 + (map_size2 / desc_size2) * 24 + 8;
                UINTN used = (UINTN)(p - boot_info_buf);
                if (used + need > HB_INFO_SIZE) {
                    Print(L"Memory map too large for the boot info buffer (%u entries, %u bytes free)\r\n",
                          (UINT32)(map_size2 / desc_size2), (UINT32)(HB_INFO_SIZE - used));
                    goto hang;
                }
            }

            struct mb2_tag_mmap *t_mmap = (struct mb2_tag_mmap *)p;
            t_mmap->type = 6;
            t_mmap->entry_size = 24;
            t_mmap->entry_version = 0;
            UINT8 *ep = p + 16;  /* after tag header */

            UINTN n_entries = map_size2 / desc_size2;
            for (UINTN j = 0; j < n_entries; j++) {
                EFI_MEMORY_DESCRIPTOR *d =
                    (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mmap2 + j * desc_size2);

                UINT32 mb_type;
                switch (d->Type) {
                case EfiConventionalMemory:
                case EfiBootServicesCode:
                case EfiBootServicesData:
                case EfiLoaderCode:
                case EfiLoaderData:
                    mb_type = 1; break;  /* Available */
                case EfiACPIReclaimMemory:
                    mb_type = 3; break;
                case EfiACPIMemoryNVS:
                    mb_type = 4; break;
                default:
                    mb_type = 2; break;  /* Reserved */
                }

                struct mb2_tag_mmap_entry *me =
                    (struct mb2_tag_mmap_entry *)ep;
                me->addr = d->PhysicalStart;
                me->len  = d->NumberOfPages * 4096ULL;
                me->type = mb_type;
                me->reserved = 0;
                ep += 24;
            }
            t_mmap->size = (UINT32)(ep - p);
            p = ep;
            p = (UINT8 *)(((UINTN)p + 7) & ~(UINTN)7);
        }

        /* End tag */
        struct mb2_tag_hdr *t_end = (struct mb2_tag_hdr *)p;
        t_end->type = 0;
        t_end->size = 8;
        p += 8;

        mbi->total_size = (UINT32)(p - boot_info_buf);
    }

    /* 7. ExitBootServices */
    {
        UINTN  map_size3 = 0, desc_size3;
        UINT32 desc_ver3;
        UINTN  map_key3;
        EFI_MEMORY_DESCRIPTOR *mmap3 = NULL;
        /* kernel is told the final map's view of the acpi tables below */
        Print(L"Loader done, starting the kernel\r\n");
        kl_close();

        uefi_call_wrapper(BS->GetMemoryMap, 5,
                          &map_size3, mmap3, &map_key3,
                          &desc_size3, &desc_ver3);
        map_size3 += 4 * desc_size3;
        UINTN map_cap3 = map_size3;   /* GetMemoryMap shrinks map_size3: the retry needs the whole buffer */
        uefi_call_wrapper(BS->AllocatePool, 3,
                          EfiLoaderData, map_size3,
                          (void **)&mmap3);
        uefi_call_wrapper(BS->GetMemoryMap, 5,
                          &map_size3, mmap3, &map_key3,
                          &desc_size3, &desc_ver3);

        status = uefi_call_wrapper(BS->ExitBootServices, 2,
                                   ImageHandle, map_key3);
        if (EFI_ERROR(status)) {
            /* Map key changed - retry once */
            map_size3 = map_cap3;
            uefi_call_wrapper(BS->GetMemoryMap, 5,
                              &map_size3, mmap3, &map_key3,
                              &desc_size3, &desc_ver3);
            status = uefi_call_wrapper(BS->ExitBootServices, 2,
                                       ImageHandle, map_key3);
        }

        /* post-EBS snapshot of the acpi tables (see kacp_tag). the configuration
         * table array lives in runtime memory and stays readable. when the table
         * has several acpi 2.0 entries, prefer one whose xsdt has a DMAR, else the
         * last (what Linux ends up with). */
        if (g_kacp && !EFI_ERROR(status)) {
            struct kacp_tag *kt = g_kacp;
            UINT8 *f20, *l20, *pick = NULL;
            UINT32 n20 = kacp_list(SystemTable, kt->new_list, &f20, &l20);
            pick = l20;
            if (n20 > 1) {
                for (UINTN ti = 0; ti < SystemTable->NumberOfTableEntries; ti++) {
                    if (!kacp_guid_is20((UINT8 *)&SystemTable->ConfigurationTable[ti].VendorGuid)) continue;
                    struct kacp_set tmp;
                    UINT8 *vt = (UINT8 *)SystemTable->ConfigurationTable[ti].VendorTable;
                    kacp_analyze(vt, &tmp);
                    if (tmp.dmar) { pick = vt; }
                }
            }
            if (pick) {
                kacp_analyze(pick, &kt->new_);
                kt->new_.nacpi20 = n20;
                UINTN rl = pick[15] >= 2 ? 36 : 20;
                for (UINTN ri = 0; ri < rl; ri++) kt->new_rsdp[ri] = pick[ri];
                kt->flags |= 1u;
                if (kt->new_.rsdp != kt->old.rsdp) kt->flags |= 2u;
                if (kt->new_.xsdt != kt->old.xsdt) kt->flags |= 4u;
            }
            kt->old.mtype  = kacp_memtype(mmap3, map_size3, desc_size3, kt->old.xsdt);
            kt->new_.mtype = kacp_memtype(mmap3, map_size3, desc_size3, kt->new_.xsdt);
        }
    }

    /*
     * NO MORE EFI BOOT SERVICES FROM HERE.  We're in 64-bit long mode,
     * still on EFI's page tables for the moment.  Below we install our
     * own RWX tables, copy the kernel to its fixed low addresses, then
     * jump - none of that uses boot services.
     */

    /* 8. Init COM1 serial (115200 8N1) */
    serial_out(0x3F9, 0x00); /* IER: disable ints */
    serial_out(0x3FB, 0x80); /* LCR: DLAB on */
    serial_out(0x3F8, 0x01); /* DLL: 115200 baud */
    serial_out(0x3F9, 0x00); /* DLH: 0 */
    serial_out(0x3FB, 0x03); /* LCR: 8N1, DLAB off */
    serial_out(0x3FA, 0xC7); /* FCR: FIFO enable */
    serial_out(0x3FC, 0x03); /* MCR: DTR+RTS */

    serial_str("EFI_LOADER: entry=0x");
    serial_hex(entry_point);
    serial_str("\r\n");
    serial_str("EFI_LOADER: cmdline=");
    serial_str(redact_cmdline(mb2_cmdline));
    serial_str("\r\n");
    if (EFI_ERROR(status))
        serial_str("EFI_LOADER: WARN ExitBootServices failed twice, going on\r\n");

    /* the page tables live in the hand-off block. Boot services are gone, so this code owns
        *    all conventional memory and may replace the firmware's page tables. Map 0..512 GiB
        *    identity with 1 GiB pages, present and writable, NX clear. That makes the fixed low
        *    kernel range writable for the copy and executable for the jump, whatever the firmware
        *    did with its own pages. The W^X policy on EFI code pages is what hung the copy done
        *    before ExitBootServices. The tables are filled in above, with the hand-off block. */
    __asm__ volatile("cli\n\tmov %0, %%cr3" : : "r"((UINT64)(UINTN)(hb + HB_PML4)) : "memory");
    serial_str("EFI_LOADER: RWX paging installed\r\n");

    /* a PC speaker beep, so you can hear that the loader is running. */
    serial_out(0x43, 0xB6);
    serial_out(0x42, 0xA9);  /* 1000 Hz low byte */
    serial_out(0x42, 0x04);  /* 1000 Hz high byte */
    {
        UINT8 tmp = serial_in(0x61);
        serial_out(0x61, tmp | 0x03);
    }
    for (volatile UINTN d = 0; d < 50000000ULL; d++) {}
    {
        UINT8 tmp = serial_in(0x61);
        serial_out(0x61, tmp & 0xFC);
    }

    serial_str("EFI_LOADER: beep done, jumping\r\n");
    /* echo the cmdline AS STORED in the tag, right before the jump, so a lost
     * cmdline can be pinned to the loader or the kernel side. */
    serial_str("EFI_LOADER: tag cmdline=");
    serial_str(redact_cmdline((const char *)(boot_info_buf + 16)));
    serial_str("\r\n");
    serial_str("EFI_LOADER: trampoline at 0x");
    serial_hex((UINT64)(UINTN)(hb + HB_CODE));
    serial_str(", segments ");
    serial_hex(hb_nseg);
    serial_str("\r\n");

    /* the trampoline copies the PT_LOAD segments from the hand-off block and jumps. Nothing
        *    in this loader image (code, data, stack) is touched from here, since the image may
        *    lie inside the kernel's load range. The trampoline copies p_filesz from the embedded
        *    kernel, which is clear of every segment, zeroes .bss, prints HB_MSG and enters
        *    _start_efi64 with EAX = the MB2 magic and EBX = the info block (below 4 GB). */
    {
        hb_tramp_fn tramp = (hb_tramp_fn)(void *)(hb + HB_CODE);
        tramp((UINT64)(UINTN)(hb + HB_SEGS), hb_nseg,
              (UINT64)(UINT32)(UINTN)boot_info_buf, entry_point,
              (UINT64)(UINTN)(hb + HB_STACK_TOP), (UINT64)(UINTN)(hb + HB_MSG));
    }

    /* Never reached */
    while (1) { __asm__ volatile("hlt"); }

hang:
    Print(L"\r\nPress any key to reboot...\r\n");
    uefi_call_wrapper(ST->ConIn->Reset, 2, ST->ConIn, FALSE);
    {
        EFI_INPUT_KEY key;
        UINTN idx;
        uefi_call_wrapper(BS->WaitForEvent, 3, 1, &ST->ConIn->WaitForKey, &idx);
        uefi_call_wrapper(ST->ConIn->ReadKeyStroke, 2, ST->ConIn, &key);
    }
    return EFI_LOAD_ERROR;
}
