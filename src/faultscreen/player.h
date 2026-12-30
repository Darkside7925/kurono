#pragma once
#include <stdint.h>
// draws the fault screens. no allocation, no floating point, no libraries, nothing of
// kurono but the glyphs of its text font: the hypervisor uses it as well.

struct FsTarget {
    void*    pixels;
    uint32_t w, h, stride;          // stride in bytes
    uint8_t  bytes;                 // per pixel: 4, 3 or 2
    uint8_t  r, g, b;               // shift of each colour; 2 bytes: always 5-6-5
};
enum FsAct { FS_NONE = 0, FS_RESTORE = 1, FS_REBUILD = 2, FS_WHAT = 3, FS_OFF = 4 };
enum FsKeyIn { FS_UP, FS_DOWN, FS_ENTER, FS_BACK };

struct FsPlayer;                    // lives in the memory the caller gives

// how much memory a file needs; 0 = it is damaged, foreign or its hash is wrong
uint32_t fs_need(const void* file, uint32_t len);
// without memory for the pictures or without a good file it draws the plain screen: dark,
// same words, same choices. that needs only FS_MIN bytes. mem: 16 byte aligned. the file
// has to stay where it is. still: for people who switched motion off.
#define FS_MIN 0x10000u
FsPlayer* fs_init(void* mem, uint32_t mem_len, const void* file, uint32_t len, bool still, uint32_t now);
bool fs_is_plain(const FsPlayer* p);
void fs_words(FsPlayer* p, const char* line1, const char* line2);   // of the plain screen
void fs_details(FsPlayer* p, const char* text);     // "what happened"
void fs_can(FsPlayer* p, FsAct a, bool yes);        // a choice that is not possible here is passed over

void fs_key(FsPlayer* p, FsKeyIn k, uint32_t now);
int  fs_selected(const FsPlayer* p);                // 0..3
FsAct fs_running(const FsPlayer* p);
// the action that is due now, once. never sooner than FS_REGRET ms after its key.
#define FS_REGRET 500u
FsAct fs_due(FsPlayer* p, uint32_t now);
void fs_progress(FsPlayer* p, uint32_t part, uint32_t now);         // of rebuild, 0..4096
void fs_done(FsPlayer* p, uint32_t now);            // rebuild is ready
bool fs_over(const FsPlayer* p, uint32_t now);      // the animation of the action has ended
void fs_failed(FsPlayer* p, const char* why, uint32_t now);         // it did not work: calm again, with a reason
void fs_frame(FsPlayer* p, const FsTarget* t, uint32_t now);
// the same in parts, for a caller with several processors: begin once, then rows in any
// order and at the same time, each processor with its own fs_work() bytes, then end once.
uint32_t fs_work();
void fs_begin(FsPlayer* p, uint32_t now);
void fs_rows(const FsPlayer* p, const FsTarget* t, uint32_t from, uint32_t to, void* work);
void fs_end(FsPlayer* p, const FsTarget* t, uint32_t now);
int32_t fs_live(const FsPlayer* p, uint32_t channel, uint32_t now); // one of the moving numbers, for tests
