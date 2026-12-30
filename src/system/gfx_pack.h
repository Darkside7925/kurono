// gfx_pack: the optional Mesa graphics pack for Linux programs
//
// the packages are Alpine v3.23 packages (the same release the Store's native apps use),
// installed into the shared alpine layer by StoreNative's package path (signed index,
// kapk verification, resumable download). the set comes from the PCI display devices:
//   Intel  mesa-dri-gallium (iris, crocus) + mesa-vulkan-intel (anv, hasvk) + intel-media-driver
//   NVIDIA mesa-dri-gallium (nouveau) + mesa-vulkan-nouveau (nvk)
//   common mesa, egl, gbm, gl, gles, vulkan-loader, mesa-vulkan-swrast (software fallback)
// a machine with both Intel and NVIDIA gets the union, shared libraries once.
#pragma once
#include "../kernel/types.h"

namespace GfxPack {

enum Kind : uint8_t { K_NONE = 0, K_INTEL = 1, K_NVIDIA = 2, K_VIRTIO = 4 };
enum Phase : uint8_t { NOT_NEEDED = 0, NOT_INSTALLED, DOWNLOADING, INSTALLED, FAILED };

struct Info {
    uint8_t  phase;            // Phase
    uint8_t  kind;             // Kind bitmask
    uint8_t  pct;              // 0..100 while downloading
    uint8_t  pad;
    uint64_t size_bytes;       // installed bytes this machine needs
    uint64_t dl_done, dl_total;
    char     version[32];      // installed Mesa version
    char     label[96];        // one line of what it is doing
    char     why[128];         // failure reason in plain words
};

void BootInit(const char* cmdline);   // kurono.gpu=0, kurono.gfxpci=VVVV:DDDD (test)
bool Needed();                        // this machine has a gpu a driver container of this build serves
Info State();
bool Start();                         // background install; false when busy, installed or not needed
bool Remove();                        // remove the packages no app or other pack needs
void Cancel();                        // stop the running job (keeps downloaded packages for resume)
uint64_t SizeBytes();                 // installed bytes for this machine's package set
const char* KindName();               // "Intel", "NVIDIA", "Intel and NVIDIA", "Virtio"
bool FirstBootDefault();              // needed and the network is up

// the installed pack seen by every Linux program without env tricks: /usr/... maps to
// /apps/alpine/root/usr/... when the pack marker is there
bool ResolvePath(const char* abs, char* out, int cap);

// boot self test: kurono.gfxtest=install|remove|cycle|status|expectfail|gl...
void SetBootTest(const char* spec);
bool BootTestPending();
void BootTestEntry();

}  // namespace GfxPack
