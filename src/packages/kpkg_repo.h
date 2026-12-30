// kpkg repository client, format v3.
//
// what the server hosts under /packages/:
//   index.json       the package list (JSON, "version": 3), signed
//   index.json.sig   "kpkg-sig-1 <keyid> <128 hex>": ed25519 over the exact bytes of index.json
//   <url of each package>   a plain ustar archive, hashed in chunks (see below)
//
// trust chain: the ed25519 public key is compiled into this file. the signed
// index carries, for every package, the sha-256 of each 4 MiB chunk of its
// payload. every chunk is checked BEFORE its bytes are unpacked, so a tampered
// payload never reaches the file tree, a big package unpacks as it streams (no
// whole-archive buffer) and a download that dies resumes at the last finished
// entry. the transport (https through kfetch with a verified certificate, plain
// http as the last resort) therefore only matters for privacy, not integrity.
//
// the index is also refused when its serial is lower than the highest one this
// machine has accepted (rollback), or when its signature fails. the previous
// verified index stays in use.
#pragma once
#include "../kernel/types.h"

#define KR_MAX_ITEMS     48
#define KR_MAX_DEPS       8
#define KR_MAX_INSTALLS   6
#define KR_MAX_CHUNKS   128      // 128 * 4 MiB = 512 MiB per package
#define KR_NAME_LEN      32
#define KR_LEVEL          1      // this client's level; an item's min_kurono must be <= it

namespace KpkgRepo {

struct Item {
    char     name[KR_NAME_LEN];
    char     version[24];
    char     desc[96];
    char     category[16];
    char     license[32];
    char     sha256[65];          // of the whole payload
    char     url[200];            // path on the server, starts with /packages/
    char     root[64];            // where the archive unpacks, default "/"
    char     post[40];            // built in post-install step ("" or "firefox")
    char     deps[KR_MAX_DEPS][KR_NAME_LEN];
    int      ndeps;
    char     installs[KR_MAX_INSTALLS][96];   // absolute paths the package owns (remove deletes these)
    int      ninstalls;
    uint64_t size;                // payload bytes
    uint64_t unpacked;            // bytes once unpacked (informational)
    uint32_t chunk;               // chunk size in bytes (0: one hash for the whole payload)
    uint32_t min_kurono;
    int      strip;               // leading path components dropped from every archive entry
    int      nchunks;
    char     (*chunks)[65];       // KR_MAX_CHUNKS hex hashes when nchunks > 1, else null
    char     source[128];         // where the source of a GPL package lives
};

struct Installed {
    char name[KR_NAME_LEN];
    char version[24];
    char installs[KR_MAX_INSTALLS][96];
    int  ninstalls;
    char deps[KR_MAX_DEPS][KR_NAME_LEN];
    int  ndeps;
};

struct Progress {
    char     name[KR_NAME_LEN];
    char     phase[24];           // idle, index, download, unpack, done, failed
    uint64_t done, total;         // payload bytes
    int      pct;
};

// test / mirror rig (kurono.kpkg.* boot flags)
void SetMirror(uint32_t ip, uint16_t port);    // plain http to ip:port instead of kurono.satorut.com
bool SetMirrorText(const char* a_b_c_d_port);    // "10.0.2.2:8099"
bool AddTrustedKey(const char* hex64);         // an extra public key for this boot (test rig)
void SetKillAfterChunks(int n);                // abort the next install after n chunks, as if cancelled
void SetBackground(bool on);
typedef bool (*PostHook)(const char* hook_name);
void SetPostHook(PostHook h);                  // runs the item's "post" step (firefox: launcher wiring)
bool HasMirror();
bool MirrorControl(const char* path);          // test rig: GET a control url on the mirror

// for system updates (system/sysupdate): the same endpoints, keys and signature line as the index.
bool Fetch(const char* path, uint8_t* dst, uint32_t cap, uint32_t* len, char* why, int whymax);
bool FetchRange(const char* path, uint64_t first, uint32_t want, uint8_t* dst, char* why, int whymax);   // want <= 4 MiB
bool VerifyDetached(const uint8_t* data, uint32_t n, const char* sigtext, int siglen);

// repository
bool Sync(bool force_net);                     // fetch + verify + load the index. false: nothing changed
int  LastFailure();                            // after Sync: 0 ok, 1 not reachable, 2 refused (signature, rollback, malformed)
bool LoadCached();                             // use the last verified index from disk (no network)
bool Loaded();
int  Count();
const Item* At(int i);
const Item* Find(const char* name);
uint32_t Serial();

// installed state
const Installed* InstalledFind(const char* name);
int  InstalledCount();
const Installed* InstalledAt(int i);
bool IsBuiltIn(const Item* it);                // every path it installs already exists, no kpkg record
bool HalfInstalled(const char* name);          // a failed or cancelled install left a journal
void DropHalf(const char* name);               // another route installed it: forget the journal
void g_inst_reload_for_test();                // test rig: drop the in-memory records and read the file again
int  VersionCompare(const char* a, const char* b);   // <0, 0, >0

// operations (each sets LastMessage)
bool Install(const char* name, bool force);    // with dependencies
bool InstallBuiltin(const char* name, bool force);   // "firefox": the package compiled into the kernel (no index needed)
bool Remove(const char* name, bool force);     // refuses while another installed package depends on it
bool Update(const char* name);
bool UpdateAll(int* updated);                  // sync first; updates every installed package that has a newer version
int  PendingUpdates();
const char* LastMessage();
bool LastMessageShown();                       // the last message was already printed to the shell as a progress line
void GetProgress(Progress* out);
uint32_t Retries();                            // chunk fetches that had to be repeated since boot
uint64_t BytesFetched();                       // payload bytes pulled over the wire since boot

// boot self test (kurono.kpkgtest=NAME): sync, install, remove, update, tamper, resume
void BootTest(const char* name);
bool BootTestPending();
void BootTestEntry();

}  // namespace KpkgRepo
