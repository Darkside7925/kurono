#pragma once
//  colour emoji and fallback fonts, read from two pack files the first time they are needed:
//  EMOJI.PAK (pictures, index, names) and FALLBK.PAK (outline fonts). built by
//  tools/emoji/mk_fontpack.py. shared by the kernel and the ring-3 kui programs; each registers
//  how to read the packs.
#include "../kernel/types.h"

namespace Emoji {

enum { PAK_EMOJI = 0, PAK_FALLBACK = 1 };
// read len bytes at off of pack `pak` into dst; false = not available
typedef bool (*ReadFn)(int pak, uint64_t off, void* dst, uint32_t len);
void SetReader(ReadFn fn);
// nothing is read or unpacked on a drawing path: a worker the platform owns calls Work() until
// it returns false. kick is called when there is something new to do; clock is in ms.
typedef void (*KickFn)();
typedef uint32_t (*ClockFn)();
void SetWorker(KickFn kick, ClockFn clock);
bool Work();                    // one job on the worker; true when more is waiting
void Preload();                 // index, names and the fallback index, at idle
bool Pending();                 // jobs outstanding or a picture still fading in
uint32_t Generation();          // bumps when something drawn blank can now be drawn
void SetEnabled(bool on);       // kurono.emoji=0
bool Enabled();
bool Available();               // enabled and the index is loaded; never reads
bool Present();                 // the pack file is there (one small read: not for drawing)

struct Hit {
    int  entry;          // picture index, -1: not loaded yet, leave the place empty
    int  bytes;          // of the utf-8 the picture stands for
    bool text_default;   // a lone symbol that is text unless followed by fe0f
};
// s points at a code point; true when a picture stands for what starts there
bool Match(const char* s, Hit* h);
// premultiplied 0xAARRGGBB, size x size, cached. null: not there yet (it has been asked for).
// fade: 0..256, rising over the first moments after it arrives.
const uint32_t* Picture(int entry, int size, int* fade);

// the picker's view of the index
int  Count();
bool Listed(int entry, int* group, int* order);   // false for skin tone variants and parts
const char* Name(int entry);                      // "name|more|keywords"
int  Utf8(int entry, char* out, int cap);         // the fully qualified bytes

// the face number (stb_truetype_glue) of a fallback font that has cp; -1 when none has it,
// -2 when it is being loaded (ask again after Generation() changed)
int FallbackFace(uint32_t cp);

}  // namespace Emoji
