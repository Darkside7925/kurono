#pragma once
#include "types.h"

// the nvidia gpu through a kld container (nouveau from linux 6.18.71, family "nouveau"):
// flags, start gate, power-on. It starts by itself after the desktop, through the shared start
// guard (hw_trial, name "nvidia"), and only when no screen hangs on the card.
// see kld/NVIDIA.md.
//
//   kurono.kld.nvidia=0            never start it (Settings > Devices has a switch too)
//   kurono.kld.nvidia=1            start it with the boot, without the guard (rig)
//   kurono.kld.nvidia.args=a+b     extra container words (selftest, debug:..)
//   kurono.kld.nvidia.screen=1     also when the boot picture lives on this card (discrete mode)
//   kurono.kld.nvidia.power=0      no acpi power-on when the card is absent
//   kurono.kld.nvidia.fbtest=1     rig: pretend the boot picture is on the card

namespace KldNvidia {

constexpr uint16_t VENDOR = 0x10DE;
constexpr uint16_t DEVICE = 0x2F58;   // gb205m, rtx 5070 ti laptop

void BootParse(const char* boot_cmdline, bool safe_boot);
bool Wanted();     // kurono.kld.nvidia=1: the boot path starts it, without the guard
bool Off();        // =0, safe start, or the card belongs to the linux guest
// this machine has a card the container drives (without power counts too) and nothing keeps
// the driver off: a screen on the card, a boot option, the linux guest.
bool MayServe();
void Entry();      // kernel process: the start by itself
// the linear framebuffer the firmware left, in bus addresses
void NoteBootFramebuffer(uint64_t phys);
// the acpi half of the power-on, given by the kernel main file. true = the
// card answers now.
void SetPowerHook(bool (*fn)());
// before the match loop: bring the card up when it is not on the bus
void Prepare();
// may the container start on this function? logs the reason when not.
bool AllowStart(uint32_t bdf);
// extra argv words, returns the new count
int  AppendArgs(const char** av, int n, int max);
// the last outcome in one line, for `kos` and settings
const char* Status();
void ContainerExited(int rc);

}  // namespace KldNvidia
