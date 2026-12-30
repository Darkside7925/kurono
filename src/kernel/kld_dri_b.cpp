// the second /dev/dri server: card1 and renderD129, see kld_dri_a.cpp. what it
// tells the rest of the kernel goes through the *B functions in kld_dri_two.cpp,
// which mark its ids.
#include "../linux/dri_dev.h"
#define KldDri                 KldDriB
#define KLD_DRI_MARK            0x10000000u   // TAG in kld_dri.h: on every id a caller's fd holds
#define LinuxSyscallDriWake     LinuxSyscallDriWakeB
#define LinuxSyscallDriFileWake LinuxSyscallDriFileWakeB
#define KDone    KDoneB
#define OnAttach OnAttachB
#define OnDetach OnDetachB
#include "kld_dri.cpp"
