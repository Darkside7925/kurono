#pragma once
#include "../kernel/types.h"
#include "../proc/spinlock.h"

//  who may use the camera and the microphone. one Store per device holds the
//  switch, the saved answers, the answers for this run and the one open
//  question; video_dev.cpp and pulse_server.cpp ask it and act on it.

struct LinuxProcess;

namespace Privacy {

constexpr int PATH = 128;
constexpr int APPS = 24, MARKS = 32;

// the asking process, the program tree it belongs to and the files both run.
// a tree is a process group: helpers share the answer of the program that
// started them, a second copy started on its own is asked by itself.
struct Id { uint32_t pid, gen, task; };      // linux pid, its record's generation, the scheduler's pid
struct Who {
    Id   self, tree;     // tree: the process that started the program
    char prog[PATH], root[PATH];
    bool can_always;     // both files are in protected folders and neither runs other people's code
};
bool Describe(LinuxProcess* p, Who* w);          // vfs and heap work: never with a spinlock held
bool DescribeCurrent(Who* w);
bool DescribeTask(uint32_t kernel_pid, Who* w);
bool Alive(const Id& id);
bool SameProgram(const Who& a, const Who& b);    // same tree and same files
bool SameCaller(const Who& a, const Who& b);     // same file, and the same process or tree
void RealFile(const char* spelled, char* out);   // PATH bytes; the name an answer is stored under

void TestStart();                                  // kurono.privacytest=1 (privacy_test.cpp)

enum Verdict { DENY = -13, ALLOW = 0, ASK = 1 };
enum Choice { NEVER = 0, ONCE = 1, ALWAYS = 2, NOT_NOW = 3 };

struct Question { uint32_t id, since_ms; Who who; };

struct Store {
    const char* conf;          // "enabled=0|1", "allow <program>\t<root>", "deny <program>"
    const char* name;          // for the log

    bool     Enabled();
    bool     SetEnabled(bool on);                       // the old value
    uint32_t OffCount();                                // grows with every switch-off
    Verdict  Check(const Who& w);                       // table lookups only
    Verdict  Ask(const Who& w, uint32_t* id);           // ASK: id of this program's question, 0 = another one is open
    bool     Get(Question* q);
    bool     Asking();
    bool     Answer(uint32_t id, int choice);
    void     Cancel(uint32_t id);                       // 0 = whatever is open
    void     Sweep(bool asker_waits);                   // forget programs that ended; asker_waits: the question too
                                                        // when only the asking thread is gone
    int      Count();
    bool     At(int i, char* path, int cap, int* verdict);
    int      SetApp(const char* path, int verdict, bool authorized);   // 0, -1 needs an administrator, -22

    constexpr Store(const char* file, const char* what) : conf(file), name(what) {}

    // everything below belongs to privacy.cpp
    struct App  { char prog[PATH], root[PATH]; int8_t verdict; };      // oldest first
    struct Mark { bool used, yes; uint32_t ms; Id tree; char prog[PATH], root[PATH]; };
    Spinlock lock;
    bool     loaded = false, off = false;
    int      napp = 0;
    uint32_t offs = 0, dirty = 0, saving = 0;
    App      app[APPS] = {};
    Mark     mark[MARKS] = {};
    Question q = {};

    bool    load();
    void    save();
    Verdict check(const Who& w);
    void    add_app(const char* prog, const char* root, int verdict);
    void    drop_app(const char* prog);
    void    add_mark(const Who& w, bool yes);
};

}  // namespace Privacy
