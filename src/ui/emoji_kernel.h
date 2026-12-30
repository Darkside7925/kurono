#pragma once
//  the kernel's side of ui/emoji.h: reading the packs from the KURONO partition and making them
//  visible to ring-3 programs and to firefox.

namespace EmojiKernel {
void Init(bool enabled);       // kurono.emoji=0 turns everything off
// /system/share/fonts/kurono/{EMOJI,FALLBK}.PAK for the ring-3 kui programs
void PublishForRing3();
// the colour emoji font and the fallback fonts under /system/fonts for fontconfig
void PublishForFirefox();
// once per desktop frame: the worker that reads and unpacks, the idle preload a few seconds
// after the desktop is up, and repainting what was drawn blank
void Tick();
void Kick();                   // wake the worker (the clipboard panel's thumbnails too)
// kurono.emojibench=1: time text drawing and measuring, with and without emoji
void Bench();
}
