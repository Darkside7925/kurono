// kui_r3_settings.h: the settings service client the ring-3 Settings main uses.
#pragma once

namespace SettingsBridge {
    // fetch the config and system info snapshots from the kernel settings service.
    bool Refresh();
    bool Loaded();
    // the kvfs node count the storage page shows; ring 3 cannot walk the tree.
    int NodeCount();
    // boot auth test: send one action through the service and return its ok
    bool AuthProbe(const char* action, const char* arg);
    // a number from the system info snapshot
    const char* InfoStr(const char* key, const char* def);
    int InfoInt(const char* key, int def);
    uint32_t EditGen();   // counts the writes sent to the kernel
    // the live pages: ask for new tables on a side thread / take them on the drawing thread
    bool StartFetch();
    bool TakeFetch();
}
namespace SettingsStat {
    bool Scrolling();              // the page is gliding or was just wheeled
    void Refresh(uint32_t us);     // [setst] one snapshot fetch on the drawing thread
    void Tick();                   // [setst] print a finished burst
}

// end of file.
