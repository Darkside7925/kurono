#pragma once
#include "../kernel/types.h"

// printing: the kernel side of kprintd (userprogs/kprint). starts it on demand, turns
// its events into notifications and passes the desktop's requests to it.
namespace PrintService {
    bool Enabled();                       // kurono.print=0 turns printing off
    void SetEnabled(bool on);
    void Install();                       // /usr/bin/kprintd and lp, lpstat, cancel, lpadmin, lpinfo
    void Start();                         // the watcher process, once the desktop is up
    void Ensure();                        // start the service now if it is not running
    bool Command(const char* line);       // one line of /run/kprint/cmd
    int  ReadStatus(char* out, int max);  // /run/kprint/status, nul terminated
    // kurono.printtest=URI (or "discover"): add, test page, then log the status
    void SetTest(const char* uri);
    // the document an app asked to print: path and title, in /run/kprint/request
    bool ReadRequest(char* path, int pn, char* title, int tn);
    void ClearRequest();
    void InstallRuntime();                // libcups and pdftoppm from PRINTRT.TAR, when present
}
