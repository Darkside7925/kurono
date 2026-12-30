// store_catalog.h: the Store's app catalog (kernel side). Sources: Kurono's signed kpkg repository
// (KpkgRepo, merged as source "kurono"), and the AppStream data of the distro the Linux VM runs.
// Alpine comes from appstream.alpinelinux.org (Components xml and icons), Debian from deb.debian.org
// (DEP-11 yml and icons).
#pragma once
#include "store_catalog_fmt.h"

namespace StoreCatalog {

enum State { ST_EMPTY = 0, ST_READY = 1, ST_REFRESHING = 2 };
enum Flags { F_FORCE = 1,            // refresh even if the cache is younger than a day
             F_SIZES_DEBIAN = 2 };   // also read Debian's Packages index (13 MB) for download/installed sizes (Alpine's always is)

struct Progress {
    int      state;                  // State
    bool     has_catalog;            // a usable catalog exists (cache or fresh), also while refreshing
    bool     last_ok;                // the last Refresh worked (false after a failure; the old catalog stays in use)
    char     phase[24];              // idle, alpine, debian, icons, sizes, kpkg, write, done, failed
    char     label[64];              // what is being fetched, for the UI
    uint64_t done, total;            // bytes fetched in this step / its estimate (0 = unknown)
    int      pct;                    // 0..100 over the whole refresh, approximate
    uint32_t built_unix;             // when the current catalog was built
    uint32_t count;                  // apps in the current catalog
    uint32_t sources;                // StoreCat::AV_* mask in it
    char     msg[120];               // last result / failure sentence
};

// settings
void SetAlpineBranch(const char* branch);       // default "v3.23" (the branch the guest and native installs use)
const char* AlpineBranch();
void SetDebianSuite(const char* suite);         // default "trixie"
const char* DebianSuite();
void SetMirror(const char* base_url);           // test rig: both appstream hosts and both package hosts become base_url (http://10.0.2.2:8099)

// lifecycle
void Init();                                    // load the cached catalog.bin (no network); safe to call again
unsigned DefaultSources();                      // AV_ALPINE always (native installs map by Alpine package name) + AV_DEBIAN when the VM runs Debian
bool NeedsRefresh();                            // no catalog, or older than 24 h
bool Refresh(unsigned sources, unsigned flags = 0, int distro_pref = -1);   // blocking; false: nothing changed (offline, bad data, cancelled): see msg
void Cancel();
void GetProgress(Progress* p);                  // any thread, any time
uint32_t Generation();                          // +1 every time the catalog image is replaced

// read side
const StoreCat::Reader* Cat();                  // 0 until a catalog exists
int  Count();
bool Get(int i, StoreCat::App* a);
int  FindId(const char* id);
int  FindDesktopId(const char* desktop_id);
int  FindPkg(int src, const char* pkg);         // src: StoreCat::SRC_*
int  Search(const char* q, int* out, int max, int src_mask = StoreCat::AV_ALL);
int  ByCategory(int cat, int* out, int max, int src_mask = StoreCat::AV_ALL);
int  Popular(int cat, int* out, int max, int src_mask = StoreCat::AV_ALL);
int  Recent(int* out, int max, int src_mask = StoreCat::AV_ALL);

// images (blocking network on a miss: worker thread only). paths are KVFS paths of PNG/JPEG files.
bool IconPath(int idx, char* path, int max);    // cached icon file if present (never fetches)
bool FetchIcon(int idx, char* path, int max);   // cached file, else the remote icon url, stored under /system/store/icons
bool ShotPath(int idx, int n, char* path, int max);   // cached screenshot only, no network
bool FetchShot(int idx, int n, char* path, int max);   // screenshot n (0..3), stored under /system/store/shots (named by a hash of the url)

// self test: kurono.storetest=catalog (needs kurono.store.mirror=http://10.0.2.2:PORT serving tools/store/test/mirror), kurono.storetest=catreal (real servers)
void BootTest(const char* name);
bool BootTestPending();
void BootTestEntry();

}  // namespace StoreCatalog
