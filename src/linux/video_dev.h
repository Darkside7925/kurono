#pragma once
#include "../kernel/types.h"

//  /dev/videoN for linux programs, served by the uvc kld container, with the
//  camera privacy gate: the first stream of an app asks the user.

struct LinuxProcess;
struct LinuxFd;
struct Process;
namespace Privacy { struct Store; }

namespace VideoDev {

constexpr int64_t OPEN_READY = 0x7ffe000000000001LL;

bool PathIsVideo(const char* resolved);
int  PathNode(const char* resolved);                 // n of /dev/videoN, -1 other
int64_t Open(LinuxProcess* p, const char* resolved, uint32_t flags, int* file_out);
int32_t Ioctl(LinuxProcess* p, LinuxFd* lfd, uint32_t cmd, uint64_t arg);
int64_t Mmap(LinuxProcess* p, LinuxFd* lfd, uint64_t len, uint32_t prot, uint32_t flags, uint64_t offset);
void Retain(const LinuxFd* lfd);
void Close(const LinuxFd* lfd);
uint32_t Readiness(const LinuxFd* lfd);
void TaskGone(Process* task);
void Tick();
uint32_t FileGen(int fid);
void OnClosed(uint32_t fid);
void OnContainerGone();
int  Node(const LinuxFd* lfd);

void OnAttach();
void OnNodes();                                       // /dev and /sys follow the container's table

// privacy: the switch and the answers live in linux/privacy.*, this side stops
// the streams that lose their yes.
Privacy::Store& Answers();
bool Enabled();
void SetEnabled(bool on);
bool InUse();                                         // some file is streaming
int  AppCount();
bool AppAt(int i, char* path, int cap, int* verdict);
bool SetAppVerdict(const char* path, int verdict);    // the caller speaks for the person at the screen
int  SetAppVerdict(const char* path, int verdict, bool authorized);   // 0, -1 needs an administrator, -22
bool Answer(int choice, uint32_t question);

}  // namespace VideoDev
