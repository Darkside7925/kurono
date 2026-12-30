// search_index.h: the universal search index and query engine (kernel side).
//
// one engine behind Super+Space and the modern menu bar search: apps (the
// desktop's launchers, installed kpkg apps, Firefox), Settings pages + their
// main switches, files under /home/user, a calculator and `>command`.
//
// the UI calls Query() on every keystroke from the gui thread; the file index
// is built and refreshed by the "searchidx" kernel process and swapped in under
// one spinlock, so a query never walks the filesystem. Query() and Recents()
// are the only calls the panel makes in its draw/input path (both bounded and
// lock-short); everything else is registration, recency bookkeeping or a test.
//
// Settings pages must register themselves once (system_settings.cpp, kernel
// build only): RegisterSettingsPage() for the page, RegisterSettingsItem() for
// a switch that should find its page. The ring-3 Settings build must NOT
// include this header - it reads the SettingsService info keys instead.
//
#pragma once
#include "../kernel/types.h"

namespace SearchIndex {

// result group; the panel starts a new section header when this changes
enum Cat : uint8_t {
    CAT_APP = 0,
    CAT_SETTING = 1,
    CAT_FILE = 2,
    CAT_ANSWER = 3,
    CAT_COMMAND = 4,
};

// what the panel should do with the row. payload is the argument; the panel
// maps it to its own launcher (the engine never calls the UI).
enum Act : uint8_t {
    ACT_LAUNCH_APP = 0,    // payload = app token ("terminal", "browser", a kpkg name, ...)
    ACT_OPEN_SETTING = 1,  // payload = settings module id, hint = control label ("" = page)
    ACT_OPEN_FILE = 2,     // payload = absolute path
    ACT_REVEAL_FILE = 3,   // payload = absolute path (open the containing folder)
    ACT_RUN_COMMAND = 4,   // payload = shell command text (after '>')
    ACT_COPY_ANSWER = 5,   // payload = the answer text
};

struct Result {
    uint8_t  cat;         // Cat
    uint8_t  act;         // Act
    int16_t  score;       // ranking score, higher first inside the group
    uint32_t key;         // stable recency key: pass it back to NoteUsed
    char     title[64];
    char     sub[96];     // dim second line (path, "Settings > Network", ...)
    char     payload[160];
    char     hint[40];
};

// called once at boot after KVFS + UIConfig are up (kurono_kernel.cpp). reads
// the search.* config keys, seeds the built-in apps, loads the recents file and
// starts the "searchidx" kernel process. cheap and safe to call once.
void Init();

// query, newest index snapshot, thread-safe. returns the number of rows
// written (<= max). order: answer row, command row, then apps, settings, files,
// each by descending score. an empty/blank query returns 0 (use Recents()).
int Query(const char* text, Result* out, int max);

// the recent items for an empty box, most recent first. 0 when there are none.
int Recents(Result* out, int max);

// the user launched/picked a row: move it to the front of the recents and
// schedule a persist (the index worker writes the file, never the ui thread).
void NoteUsed(const Result& r);

void ClearRecents();        // Settings > Search "clear recents"; persists at once
void RequestRescan();       // panel opening: ask the worker for an early rescan

int  IndexedFileCount();    // files currently in the snapshot
int  IndexBytes();          // bytes the snapshot occupies (memory bound)
int  SettingsCount();       // registered settings pages (0 before the ui registers)
bool Ready();               // true once the first file scan has been swapped in
bool Enabled();             // false when kurono.search=0

// registration (ui side, once at boot; safe before or after Init)
void RegisterSettingsPage(const char* id, const char* title, const char* keywords);
void RegisterSettingsItem(const char* page_id, const char* label, const char* keywords);
void RegisterApp(const char* title, const char* cmd, const char* keywords);

// boot test flags (kurono.searchtest=1|seed), wired in kurono_kernel.cpp
void ArmBootTest(const char* mode);   // mode = "1" or "seed"
bool BootTestPending();
[[noreturn]] void BootTestEntry();

}  // namespace SearchIndex
