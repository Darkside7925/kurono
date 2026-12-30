// two gpus in one laptop: the screen stays with whichever gpu drives it, and only programs the
// person picked render on the nvidia one (nouveau container). their pictures come back as linear
// buffers in system memory, like PRIME render offload on linux.
#pragma once
class KuronoShell;
namespace GpuPrime {

// the attached container is the offload gpu: programs render in software unless picked.
bool Offload();

// this one launch only (prime-run APP) is set with Once() by the thread that launches.
void Once(bool on);

// picked in /etc/kurono/nvidia-apps.conf (one app id per line, * = every program)
bool Picked(const char* app);
bool Pick(const char* app, bool on);

// what a picked program needs so Mesa takes nvk, with opengl through zink. returns the new count.
int  Put(const char** env, int n, int cap);

// prime-run APP | prime-run add|remove APP | prime-run list
int  Cmd(KuronoShell* sh, int argc, const char** argv, char* out, int mx);

}  // namespace GpuPrime
