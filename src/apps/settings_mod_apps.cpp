// the settings page for kpkg packages: installed, installable and updates. every
// action goes to the kpkg worker, never the gui thread, and the page follows the job.
#include "system_settings.h"
#include "../packages/pkgmgr.h"
#include "../system/kpkg_daemon.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../kui/kui.h"   // kui::Launch::App("store") in both builds

using namespace SettingsUI;

// most package cards one page draws (the kit keeps 64 group slots per page)
static const int APPS_MAX_CARDS = 40;

static bool same(const char* a, const char* b){
    if(!a || !b) return false;
    while(*a && *a == *b){ a++; b++; }
    return *a == *b;
}

// "12.4 MB", "820 KB"
static void size_str(unsigned long long bytes, char* out, int cap){
    char nb[16];
    if(bytes < 1024ull * 1024ull){
        IntToStr((int)((bytes + 1023ull) / 1024ull), out, cap);
        StrApp(out, " KB", cap);
        return;
    }
    unsigned long long tenths = (bytes * 10ull + 524288ull) / 1048576ull;
    IntToStr((int)(tenths / 10ull), out, cap);
    StrApp(out, ".", cap);
    IntToStr((int)(tenths % 10ull), nb, 16);
    StrApp(out, nb, cap);
    StrApp(out, " MB", cap);
}

static const char* op_word(KpkgDaemon::JobOp op){
    switch(op){
        case KpkgDaemon::OP_INSTALL:    return "Installing";
        case KpkgDaemon::OP_REMOVE:     return "Removing";
        case KpkgDaemon::OP_UPDATE:     return "Updating";
        case KpkgDaemon::OP_UPDATE_ALL: return "Updating all apps";
        case KpkgDaemon::OP_SYNC:       return "Checking for updates";
    }
    return "Working";
}
static const char* op_done_word(KpkgDaemon::JobOp op){
    switch(op){
        case KpkgDaemon::OP_INSTALL:    return "Install";
        case KpkgDaemon::OP_REMOVE:     return "Remove";
        case KpkgDaemon::OP_UPDATE:     return "Update";
        case KpkgDaemon::OP_UPDATE_ALL: return "Update all";
        case KpkgDaemon::OP_SYNC:       return "Check for updates";
    }
    return "Job";
}

static int s_open = -1;      // the app whose line is open

// a package the page lists: it came from the signed index
static bool listed(const Package* p){ return p && p->v3 && p->name[0]; }

static bool has_update(const Package* p){
    return p->state == PKG_INSTALLED && !p->builtin && p->latest_version[0] && !same(p->version, p->latest_version);
}

static void apps_on_show(){
    s_open = -1;
}

static void apps_build(){
    char buf[160], nb[24];
    KpkgDaemon::JobStatus js;
    KpkgDaemon::GetStatus(&js);
    bool busy = KpkgDaemon::IsBusy();
    bool running = busy || js.state == KpkgDaemon::KPKG_DOWNLOADING || js.state == KpkgDaemon::KPKG_QUEUED;
    // the page shows live state: a running job repaints about 4 times a second, an
    // idle page once a second. the ring-3 build only commits a frame while it is
    // asked to, and it renews the info snapshot only while drawing, so an idle page
    // that armed no frame never sees a background sync (kupdate, the shell) or the
    // tail of its own job - the package list then stayed stale after a sync.
    if(Drawing()) Graphics::RequestFrameAt(Timer::GetRealMs() + (running ? 250 : 1000));

    int pend = PackageManager::GetPendingUpdateCount();

    // the Store holds the apps: kurono packages and alpine apps in one place, each one tried on
    // kurono before it installs. this page keeps the kpkg repository details and the update
    // switch.
    Group("Store", "Kurono tries every app before it installs it.");
    if(Button("Find and update apps", "Open the store", BTN_PRIMARY)) kui::Launch::App("store");
    EndGroup();

    Group("Updates");
    if(running){
        StrCpy(buf, op_word(js.op), 160);
        if(js.package[0] && js.op != KpkgDaemon::OP_UPDATE_ALL && js.op != KpkgDaemon::OP_SYNC){ StrApp(buf, " ", 160); StrApp(buf, js.package, 160); }
        int pct = js.percent < 0 ? 0 : (js.percent > 100 ? 100 : js.percent);
        char line[96]; StrCpy(line, js.message[0] ? js.message : "Starting", 96);
        // first letter up, as the other pages show their job lines
        if(line[0] >= 'a' && line[0] <= 'z') line[0] = (char)(line[0] - 32);
        IntToStr(pct, nb, 24); StrApp(nb, "%", 24);
        Meter(buf, nb, pct, line);
    } else {
        const char* sm = PackageManager::GetLastSyncMessage();
        if(pend > 0){
            IntToStr(pend, nb, 24); StrCpy(buf, nb, 160); StrApp(buf, pend == 1 ? " app has a new version" : " apps have a new version", 160);
            if(Button(buf, "Update all", BTN_PRIMARY)){ KpkgDaemon::RequestOp(KpkgDaemon::OP_UPDATE_ALL, nullptr, false); Graphics::MarkUIDirty(); }
        }
        const bool looked = PackageManager::RepoSigned();
        if(Button(pend > 0 ? "Look once more" : looked ? "Everything is up to date" : "Not checked yet", "Look for updates", BTN_SECONDARY, looked && sm && sm[0] ? sm : nullptr)){
            KpkgDaemon::RequestOp(KpkgDaemon::OP_SYNC, nullptr, false);
            Graphics::MarkUIDirty();
        }
        if(js.state == KpkgDaemon::KPKG_DONE || js.state == KpkgDaemon::KPKG_FAILED){
            const bool ok = js.state == KpkgDaemon::KPKG_DONE;
            StrCpy(buf, op_done_word(js.op), 160);
            if(js.package[0] && js.op != KpkgDaemon::OP_UPDATE_ALL && js.op != KpkgDaemon::OP_SYNC){ StrApp(buf, " ", 160); StrApp(buf, js.package, 160); }
            Info(buf, ok ? "Done" : "Failed", js.message[0] ? js.message : nullptr, ok ? T().success : T().danger);
        }
    }
    EndGroup();

    int n = PackageManager::GetPackageCount();
    int shown = 0;
    // one line for each app, what can be done with it when the line is opened
    Group("From Kurono", "The signed list of kurono.satorut.com.");
    for(int i = 0; i < n && shown < APPS_MAX_CARDS; i++){
        const Package* p = PackageManager::GetPackage(i);
        if(!listed(p)) continue;
        shown++;
        PushId(i + 1);

        bool upd = has_update(p);
        bool this_busy = running && same(js.package, p->name) &&
                         js.op != KpkgDaemon::OP_UPDATE_ALL && js.op != KpkgDaemon::OP_SYNC;
        const char* chip;
        if(this_busy) chip = js.op == KpkgDaemon::OP_REMOVE ? "Removing" : (js.op == KpkgDaemon::OP_UPDATE ? "Updating" : "Installing");
        else if(p->builtin) chip = "Part of Kurono";
        else if(upd){ StrCpy(buf, "New: ", 160); StrApp(buf, p->latest_version, 160); chip = buf; }
        else if(p->state == PKG_INSTALLED) chip = "Installed";
        else if(p->state == PKG_BROKEN) chip = "Needs repair";
        else chip = "Get";
        if(Nav(p->name, chip, p->description[0] ? p->description : nullptr)) s_open = s_open == i ? -1 : i;
        if(s_open == i){
            char facts[96];
            const char* ver = (p->state == PKG_INSTALLED && p->version[0] && !same(p->version, "-")) ? p->version : p->latest_version;
            if(ver && ver[0]) Info("Version", ver);
            size_str(p->size_bytes ? p->size_bytes : (unsigned long long)p->size * 1024ull, facts, 96);
            Info("Download", facts);
            if(p->license[0]) Info("License", p->license);
            if(p->source[0]) Info("Source code", p->source);
            if(!running){
                const char* t[2]; int k[2], op[2], c = 0;
                if(p->state != PKG_INSTALLED && p->state != PKG_UPDATING){ t[c] = "Install"; k[c] = BTN_PRIMARY; op[c++] = KpkgDaemon::OP_INSTALL; }
                else {
                    // an app that is part of the system is not removed from here
                    if(!p->builtin){ t[c] = "Remove"; k[c] = BTN_DESTRUCTIVE; op[c++] = KpkgDaemon::OP_REMOVE; }
                    if(upd){ t[c] = "Update"; k[c] = BTN_PRIMARY; op[c++] = KpkgDaemon::OP_UPDATE; }
                }
                int hit = c ? Buttons(t, k, c) : -1;
                if(hit >= 0){ KpkgDaemon::RequestOp((KpkgDaemon::JobOp)op[hit], p->name, false); Graphics::MarkUIDirty(); }
            }
        }
        PopId();
    }
    if(shown == 0) Info("The list", running ? "On its way" : "Comes with the first look for updates");
    EndGroup();
}

extern const SettingsModule g_apps_module = {
    "apps", "Apps", "", apps_on_show, nullptr, nullptr, nullptr, apps_build
};
// end of file.
