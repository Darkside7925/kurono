// store_native.h: alpine apps installed on Kurono itself, and the trial that decides.
//
// layout (behind StoreStorage, so it can move to the ext4 data store later):
//   <root>/root/          the shared alpine layer every native app sees (usr, etc, ...)
//   <root>/db/installed   one line per package in root: "name version"
//   <root>/db/lists/N     what package N put there (kapk unpack's list)
//   <root>/apps/<key>.app one record per app the Store installed natively (key=value)
//   <root>/packs/<id>.pkgs + .state  a feature pack (gfx_pack): its closure and marker
//   <root>/verdicts       "id version verdict window_ms reason" per app+version tried
//   <root>/trial/<n>/     a trial's layer: only the packages root does not have yet, plus home/
//   <root>/cache/         APKINDEX files and downloaded .apk files (deleted after install)
// <root> = StoreStorage::Root() = /apps/alpine.
//
// every function here blocks (network, ring-3 helpers, the trial). call them only from
// the store worker (store_service.cpp). progress is written into a Progress the caller
// polls from any thread.
#pragma once
#include <stdint.h>

namespace StoreStorage {
const char* Root();                 // "/apps/alpine"
// free bytes native apps can still use: the smaller of the persistent store's free space
// and the ram that holds the live tree (a native app lives in both today).
uint64_t FreeBytes();
uint64_t DiskFreeBytes();           // the persistent store alone (KURONO.KFS today)
uint64_t RamFreeBytes();
uint64_t AppsBytes();               // what the alpine layer uses
const char* Backing();              // "kfs" (later "ext4")
}

namespace StoreNative {

enum Verdict : uint8_t { V_NONE = 0, V_KURONO = 1, V_LINUX = 2 };

enum Step : uint8_t { S_IDLE = 0, S_INDEX, S_RESOLVE, S_DOWNLOAD, S_CHECK, S_TRY, S_INSTALL, S_DONE, S_FAILED };

// why a trial failed (plain words in the UI come from this)
enum Why : uint8_t {
    W_OK = 0, W_NO_WINDOW, W_CRASHED, W_EXITED, W_ENOSYS, W_NO_START, W_HUNG,
    W_SIGNATURE, W_NETWORK, W_NO_SPACE, W_NOT_FOUND, W_INTERNAL, W_CANCELLED,
    W_UNSUPPORTED
};

struct Progress {
    volatile uint8_t step;          // Step
    volatile uint8_t why;           // Why, when step == S_FAILED (or the trial verdict)
    volatile uint8_t pct;           // 0..100 of the current step
    volatile uint8_t trial_s;       // seconds into the trial
    volatile uint32_t window_ms;    // trial: the window came up after this many ms (0 = not yet)
    volatile uint32_t faults;
    volatile int32_t  exit_code;    // -1 still running
    volatile uint64_t dl_done, dl_total;   // bytes
    volatile uint64_t need_bytes;   // installed size of what is new
    volatile uint32_t npkgs, npkgs_new;
    char line[120];                 // one human line ("Checking 14 of 28 packages")
    char detail[160];               // technical detail (package, syscall numbers, log)
};

struct AppRec {
    char id[96];
    char name[64];
    char pkg[64];
    char version[40];
    char exec[200];                 // the command line from the .desktop Exec= (field codes removed)
    char desktop[96];               // desktop file id
    uint64_t bytes;                 // installed size of the packages only this app brought
    uint32_t window_ms;             // trial: first window
    uint32_t tried_unix;
    uint8_t  verdict;               // Verdict where it runs
    uint8_t  pinned;                // the user chose the place
    uint8_t  console;               // no window: a command-line program
    uint8_t  pad;
};

struct TrialResult {
    uint8_t  verdict;               // V_KURONO pass, V_LINUX fail
    uint8_t  why;                   // Why
    uint32_t window_ms;
    uint32_t faults;
    int32_t  exit_code;
    int32_t  enosys[4];
    char     reason[120];           // plain words
};

// options for Install
struct Options {
    const char* id;                 // catalog id
    const char* name;
    const char* pkg;                // alpine package name
    const char* desktop_id;         // may be nullptr
    bool console;                   // catalog says console-application
    bool force_kurono;              // "Use Kurono anyway": install even if the trial fails
    bool skip_trial;                // a remembered Kurono verdict for this version
    uint32_t trial_ms;              // 0 = 20000
};

void Init();                        // makes the directories, loads the db (cheap)
// the whole native path: index, resolve, download, check, trial, install. returns
// 0 installed on Kurono, 1 the trial failed (nothing kept; result says why), <0 error
// (prog->why). cancel: polled between steps and every 100 ms of the trial.
int  Install(const Options& o, Progress* prog, TrialResult* result, volatile bool* cancel);
// re-run the trial of an installed (or Linux-installed) app: same download path.
int  Remove(const char* id, Progress* prog);
// start an installed native app (not sealed, real home). returns the linux pid or <0.
int  Launch(const char* id);
// installed apps
int  Count();
bool Get(int i, AppRec* out);
bool Find(const char* id, AppRec* out);
// verdicts remembered on this PC (any place): V_NONE when never tried
uint8_t Remembered(const char* id, const char* version, char* reason, int rcap);
void Remember(const char* id, const char* version, uint8_t verdict, uint32_t window_ms, const char* reason);
// the current alpine version of a package (from the cached index; "" if unknown)
// fetch the newest index and compare every native app's package with it (blocking: the
// store worker). returns how many have a newer version, -1 when it could not check.
int  CheckUpdates(volatile bool* cancel);
// the newer version CheckUpdates found for an app, false when none
bool UpdateFor(const char* id, char* to, int cap);
const char* Branch();               // "v3.23"
const char* Mirror();               // the official cdn

// plain words for a Why
const char* WhyText(uint8_t why);

// a pack: a set of root packages in the same shared layer, owned by a name (gfx_pack).
// install stages fresh packages in a trial layer, verifies them with kapk and moves them
// into the layer; <root>/packs/<id>.state is written last, after the switch.
int  PackInstall(const char* id, const char* const* roots, int nroots, Progress* prog, volatile bool* cancel);
int  PackRemove(const char* id, Progress* prog);
// true when the pack marker exists; version and installed bytes copied out
bool PackState(const char* id, char* version, int vcap, uint64_t* bytes);

// boot self test: kurono.storetest=native[:pkg] - install pkg (default foot) natively with
// the trial, check it, launch it, remove it. prints [storetest] native PASS/FAIL.
void BootTest(const char* pkg, bool console = false);   // console: the console rule (--version, 5 s)
// kurono.storetest=native[:pkg] (kurono_kernel.cpp): remember the spec at cmdline time,
// the entry runs as its own kernel process once the network is up.
void SetBootTest(const char* spec);
bool BootTestPending();
void BootTestEntry();

}  // namespace StoreNative
