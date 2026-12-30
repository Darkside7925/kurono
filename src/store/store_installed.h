#pragma once
#include "../kernel/types.h"

namespace StoreInstalled {

enum Where : uint8_t { W_BUILTIN = 0, W_KPKG = 1, W_NATIVE = 2, W_LINUX = 3, W_MYLINUX = 4 };
enum Distro : uint8_t { D_NONE = 0, D_ALPINE = 1, D_DEBIAN = 2, D_OTHER = 3 };   // D_OTHER: a My Linux that is neither
enum Flags : uint8_t {
    F_STALE    = 1,    // from the cache, the source was not asked this time (VM off)
    F_PINNED   = 2,    // in the dock (VM apps: Settings > Linux "Show in dock")
    F_UPDATE   = 4,    // a newer version exists (CheckUpdates / StoreVm::CheckUpdates ran)
    F_REMOVABLE = 8,   // the Store can remove it (kpkg, native, VM apps; not built-ins, not My Linux)
    F_HAS_DESKTOP = 16 // it has a .desktop launcher (a window app, not only a package)
};
enum Source : uint32_t {   // Rescan() mask
    R_BUILTIN = 1, R_KPKG = 2, R_NATIVE = 4, R_VM = 8, R_OWN = 16, R_ALL = 31
};

struct Entry {
    char     id[96];          // AppStream id, else "kurono.<x>" / "desktop:<desktop-id>"
    char     name[64];
    char     pkg[64];         // package name ("" when unknown)
    char     version[32];
    uint8_t  where;           // Where
    uint8_t  distro;          // Distro
    uint8_t  flags;           // Flags
    uint8_t  pad;
    uint64_t size_bytes;      // installed size, 0 = unknown
    char     exec[160];       // how to open it: "kui:<app>", "desk:<name>", "sh:<command>", "vm:<command>"
    char     desktop_id[96];  // "org.foo.Bar" (no ".desktop")
    char     icon[128];       // icon name or path as the source gave it
    char     update_to[32];   // F_UPDATE: the newer version
};

// W_NATIVE lister, set once by the Store service: fills out[] (id, name, pkg, version, size_bytes,
// exec, icon; where/flags are set here) and returns the count. Never blocks on the network.
typedef int (*NativeLister)(Entry* out, int max);
void SetNativeLister(NativeLister fn);

// rebuild the list. mask is a set of Source bits. The VM is never started. With the guest
// agent up, R_VM asks the guest. Otherwise the cached list is loaded (F_STALE). Returns the
// entry count. Worker only.
int  Rescan(uint32_t mask = R_ALL);
int  Count();
bool Get(int i, Entry* out);
int  FindById(const char* id, Entry* out = nullptr);                 // index or -1
int  FindByDesktopId(const char* desktop_id, Entry* out = nullptr);  // index or -1
int  FindByPkg(int where, int distro, const char* pkg, Entry* out = nullptr);   // where -1 / distro 0 = any
// is the package installed in that world (kpkg name, VM package, My Linux package), whatever the app list
// says. version (32 bytes) is optional.
bool PkgInstalled(int where, int distro, const char* pkg, char* version = nullptr);
// the matching rule the Store uses to never offer an installed app: id, then desktop id, then (distro, pkg).
bool IsInstalled(const char* id, const char* desktop_id, int distro, const char* pkg, Entry* out = nullptr);

// ring 3: /system/run/store/installed.bin = "KSI1", u32 version 1, u32 count, u32 sizeof(Entry), Entry[count].
bool Save(const char* path);
// how old the VM list is: 0 = read from the running guest this boot, else the cache (0xFFFFFFFF none)
uint32_t VmListAgeMs();
bool VmListIsLive();

// the update marks StoreVm::CheckUpdates found, applied to the VM entries (F_UPDATE, update_to)
void MarkUpdate(int distro, const char* pkg, const char* to_version);
void ClearUpdates(int distro);

// alpine "foot-1.20.2-r0" -> name "foot", version "1.20.2-r0"
void ApkSplit(const char* nv, char* name, int ncap, char* ver, int vcap);

// re-read the dock state into F_PINNED of the VM entries (no guest call)
void RefreshPinned();

// open an entry (a new window). false with why filled when it cannot (My Linux entries are
// read-only; a VM app needs the guest, it is started like the Settings dock tile does).
bool Open(const Entry& e, char* why, int cap);

// unit-style check of the built-in and kpkg lists (and the parsers): prints [storetest] lines,
// returns true when everything holds. kurono.storetest=installed
bool SelfTest();

}  // namespace StoreInstalled
