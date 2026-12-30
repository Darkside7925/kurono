// the workshop's test guest: a freshly built Kurono in its own vm, driven through kwork,
// with a throwaway disk, a channel into the guest and a stop at the desk.
#pragma once
#include "../kernel/types.h"

namespace WorkGuest {
    // the vm host's hooks (vm host thread)
    bool Wanted();                       // the kurono guest being created is ours
    void Attach();                       // ram exists, devices are being registered
    void SetChannel(uint64_t gpa);       // where mb2_boot put the block
    void BeforeTeardown();               // nobody may touch guest memory after this
    void AfterTeardown();
    void Ending(const char* why);        // the vm host's words for why it stops
    void Tick();                         // every turn of the host loop, cheap
    bool HasLog();                       // the guest's log ring (vm host thread)
    int  TakeLog(char* b, int max);

    // one request into the guest; the answer's length, or < 0: -1 no guest, -2 the agent is
    // not up yet, -3 no answer in time, -5 the guest died meanwhile. rc: the request's own
    int Request(uint32_t op, uint32_t arg, const void* in, uint32_t in_len, void* out, uint32_t out_max, uint32_t timeout_ms, int* rc);

    // the guest's screen as 32 bpp rows at the size asked for; false without a guest. changed:
    // whether it differs from what was in dst
    bool Frame(uint32_t* dst, int w, int h, int stride_px, bool* changed);
    void ScreenSize(int* w, int* h);

    // the person at the desk
    void OwnerStop();                    // guest off, the running kwork and its children killed, latch set
    void OwnerContinue();
    bool Stopped();
    bool Running();
    bool Tried(uint64_t build);          // a kernel with this build id came up in here and did not die
    uint32_t BeatAgeMs();                // since the guest last said it is alive
    bool Busy();                         // a kwork is at work (its pid is alive)
    uint32_t Generation();               // changes when something starts: the window opens itself then
    uint32_t Session();                  // the linux pid the work belongs to

    // what the work is, for the window: `vm work say PHASE DONE TOTAL TEXT`
    enum Phase { W_IDLE = 0, W_BUILD, W_START, W_USE, W_TEST, W_GOOD, W_BAD, W_CRASH };
    struct Work { int phase, done, total; char text[96]; };
    void Doing(Work* w);

    int Command(int argc, const char** argv, char* out, int mx);   // vm work ...
}

// end of file.
