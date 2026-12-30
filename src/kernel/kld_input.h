#pragma once
#include "types.h"

// touchpad pointer bridge: the container's tp_logic sends deltas/buttons/wheel,
// the kernel injects them through the same USB-HID mouse path as a real mouse.
// the key bridge: the container's usbhid decoded a boot-protocol KEYBOARD
// report; the kernel hands its 8 bytes to the same native USB-keyboard path
// (Keyboard::ProcessUSBReport), so hid-input -> InputManager is exercised.
namespace KldInput {
void Pointer(int dx, int dy, uint32_t buttons, int wheel);
void SetFineScroll(bool on);   // kurono.tp.fine
// b0..b7 = the 8-byte boot-protocol keyboard report the container read.
void Key(const uint8_t report[8]);
// the container's hid-input decoded an ABSOLUTE pointer report (the qemu
// usb-tablet): x/y are the device's logical 0..0x7FFF position, buttons the
// three HID mouse bits. the kernel rebuilds the same 6-byte absolute report the
// native USB tablet path uses and injects it through Mouse::ProcessUSBAbsReport,
// so the sample reaches InputManager exactly as a real tablet's would.
void PointerAbs(int x, int y, uint32_t buttons);
void SetVerbose(bool on);
// key edges the container has delivered through the bridge (self-test / diag).
uint32_t KeyReports();
uint32_t LastKeyUsage();
// absolute pointer samples the container has delivered through the bridge.
uint32_t AbsReports();
// of those, how many actually moved the desktop cursor (the decoded route).
uint32_t AbsMoved();
// kurono.kldtest=usbxhci proves the injected sample reached the desktop.
// kurono.kld.hid=tablet picks the tablet half, and kurono.kld.taptest=1 checks tap-to-click.
void TapTestEntry();
// kurono.tp.fingertest=1: from 20 s after boot, two fingers scroll down and up 125 times a second, over and over,
// through the same call the pad's container makes. moves nothing else.
void FingerTestEntry();
void SelfTestEntry();
}
// end of file.
