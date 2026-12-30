// kld model device: a synthetic pci display adapter for rigs without hardware.
// kurono.kld.model=i915[:edp|:tc|:none] (off by default) adds one device at bdf fe:00.0 with the ids,
// config space and bar sizes of the laptop's iGPU (8086:7d67). Its bars are backed by kernel-owned ram
// frames, and config 0xFC (ASLS) points at a synthetic opregion with a synthetic vbt.

#pragma once

#include "types.h"

namespace KldModel {

// parse kurono.kld.model=. call before the broker's first pci scan.
void BootInit(const char* boot_cmdline);
bool Enabled();
// "edp", "tc" or "none": which synthetic VBT the opregion carries.
const char* Variant();

// kurono.kld.usbmodel=<r8152|ax88179|cdc_ncm>: only names the usbnet
// container's usb-redir model; it never adds a pci device.
const char* UsbModel();

// the model's bdf (fe:00.0) and its scan-table identity.
uint32_t Bdf();
bool IsModel(uint32_t bdf);
void Identity(uint16_t* vendor, uint16_t* device, uint16_t* subvendor,
              uint16_t* subdevice, uint32_t* class_code);

// config space of the model device. writes to the bar registers are refused
// by the broker before they get here.
uint32_t CfgRead(uint32_t off, uint32_t width);
void CfgWrite(uint32_t off, uint32_t width, uint32_t val);

// the model's host bridge (00:00.0) config, read-only.
uint32_t HostCfgRead(uint32_t off, uint32_t width);

// bar sizing without the all-ones write protocol.
uint64_t BarSize(uint32_t idx);
// the backing frame of one bar page, allocated and zeroed on first use; 0 for
// a page the model leaves unbacked (never mapped).
uint64_t BarPagePhys(uint32_t idx, uint64_t page);

// before each container start: zero the device state (bar pages, config).
//
void ResetForContainer();

// the synthetic opregion: true when [phys, phys+bytes) lies inside it.
bool OwnsOpRegion(uint64_t phys, uint64_t bytes);

}  // namespace KldModel

// end of file.
