// store_api.h: the one interface the Store app uses. kernel build: StoreApi::* are defined in
// store/store_service.cpp. Every call here is cheap and never blocks. Installs, removals, catalog
// refreshes and image fetches are queued to the store worker, a kernel process, and their progress is
// read back with CurrentJob, JobFor and CatalogProgress.
#pragma once
#include <stdint.h>
#include "store_catalog_fmt.h"

namespace StoreInstalled { struct Entry; }

namespace StoreApi {

enum Place : uint8_t { PL_NONE = 0, PL_BUILTIN, PL_KPKG, PL_KURONO, PL_LINUX, PL_MYLINUX };

enum JobKind : uint8_t {
    J_NONE = 0,
    J_INSTALL,          // Kurono package: kpkg. Alpine app: trial, then Kurono or Linux
    J_INSTALL_LINUX,    // straight into Linux (no trial)
    J_INSTALL_KURONO,   // "Use Kurono anyway": the trial runs, the app stays on Kurono either way
    J_REMOVE,
    J_UPDATE,
    J_TRY_KURONO,       // an app in Linux: try it on Kurono again, move it there if it works
    J_MOVE_LINUX,       // a native app: put it in Linux instead
};

enum JobStep : uint8_t {
    JS_QUEUED = 0, JS_DOWNLOAD, JS_CHECK, JS_TRY, JS_INSTALL,
    JS_LINUX_START, JS_LINUX_INSTALL, JS_REMOVE, JS_DONE, JS_FAILED, JS_CANCELLED
};

struct Job {
    char     id[96];
    char     name[64];
    uint8_t  kind;          // JobKind
    uint8_t  step;          // JobStep
    uint8_t  pct;           // of the step
    uint8_t  trial_s;       // seconds into the trial
    uint8_t  place;         // Place it ended up in (JS_DONE)
    uint8_t  why;           // StoreNative::Why of the trial / failure
    uint8_t  fell_back;     // the trial failed and it went to Linux
    uint8_t  active;
    uint32_t window_ms;     // trial: the window came up after
    uint32_t seq;           // +1 on every change
    uint32_t started_ms;
    uint64_t dl_done, dl_total;
    char     line[120];     // what is happening, plain words
    char     reason[160];   // the trial's verdict or the failure, plain words
    char     detail[160];   // technical detail (Details)
};

struct AppState {
    uint8_t  place;         // Place
    uint8_t  remembered;    // StoreNative::Verdict remembered on this PC (any version)
    uint8_t  pinned;        // the user chose the place
    uint8_t  update;        // a newer version exists
    uint8_t  busy;          // a job for it is queued or running
    uint8_t  readonly;      // On your Linux
    uint8_t  console;
    uint8_t  pad;
    uint32_t window_ms;     // its trial
    uint32_t tried_unix;
    uint64_t size;
    char     version[32];
    char     update_to[32];
    char     reason[120];   // the remembered trial reason
};

struct Space {
    uint64_t kurono_free;   // StoreStorage::FreeBytes
    uint64_t apps_bytes;    // native apps
    uint64_t linux_free;    // the guest's / (0 = unknown, Linux off)
    uint8_t  linux_distro;  // StoreInstalled::Distro, 0 = no Linux
    uint8_t  linux_running;
    uint8_t  linux_installed;
    uint8_t  online;
    char     backing[8];
};

void Init();                                // starts the worker (idempotent)

// catalog
const StoreCat::Reader* Catalog();          // 0 until one exists
uint32_t CatalogGen();
int  CatalogState(char* msg, int cap);      // StoreCatalog::State, msg = last result
void RefreshCatalog(bool force);

// per app
bool State(const char* id, AppState* out);  // false: nothing known (not installed, never tried)
bool IconPath(int idx, char* path, int max);        // cached icon, queues a fetch when missing
bool ShotPath(int idx, int n, char* path, int max); // cached screenshot, queues a fetch

// jobs
int  Request(uint8_t kind, const char* id); // 0 queued, <0 refused (busy with it, unknown id)
void Cancel();                              // the running job (never a half-written install)
bool CurrentJob(Job* out);                  // the running or last finished job
bool JobFor(const char* id, Job* out);      // the newest job of that app (running or finished)
int  QueueLength();

// installed
int  InstalledCount();
bool InstalledGet(int i, StoreInstalled::Entry* out);
bool Open(const char* id, char* why, int cap);
int  UpdatesCount();
void CheckForUpdates();               // ask the worker to look now (the Updates page)

void GetSpace(Space* out);

}  // namespace StoreApi
