// which GL/Vulkan driver a linux program gets: the gpu's own Mesa driver when a kld drm
// container serves a render node and looks healthy, Mesa's software renderer otherwise.
// one place for every launcher (store apps, firefox, glrun).
#pragma once
#include <stdint.h>

struct Process;

namespace GpuEnv {

// kurono.gpu=0 keeps every program on software rendering.
void BootInit(const char* cmdline);

// a render node is there, its container answers, and nothing has marked it bad.
bool Hardware();
bool Driving(const char* family);   // Hardware(), and this family serves it
bool ImplicitLayout();   // the driver has no format modifiers and the pages of a shared buffer are linear anyway (virtio-gpu)

// the container died or the gpu was reset too often: programs started from now on render in
// software until a container attaches again. why is logged and shown by Status().
void MarkBad(const char* why);
void OnAttach(int server, const char* family);
void OnDetach(int server);
bool HasNvidia();        // the nvidia container serves a render node, for programs picked for it
uint32_t RenderMinor();  // minor of the render node ordinary programs get

// append the environment a program needs to env[n..cap): returns the new count. software: the
// llvmpipe pair and the toolkits' cpu paths. hardware: nothing that forces a driver, Mesa's
// loader finds it from the render node.
int  Put(const char** env, int n, int cap, const char* app = nullptr);

// family of the container that serves the render node, "" before the first one
const char* Family();

// one line for settings and `kos hwreport`
int  Status(char* out, int cap);

}  // namespace GpuEnv
