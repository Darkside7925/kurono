// the iommu keeps a container's device inside the frames the broker handed to
// that container: vt-d (kld_iommu_vtd.cpp, acpi DMAR) or amd-vi
// (kld_iommu_amd.cpp, acpi IVRS). the rules are the same for both and live in
// kld_iommu.cpp. the old gpu passthrough code in src/virt/iommu.cpp is broken on
// real hardware and has nothing to do with this.
//
//

#pragma once

#include "types.h"

namespace KldIommu {

// kurono.kld.iommu=0 turns the whole thing off (containers get
// their devices with no protection: for rigs without an iommu).
int VtdUnits(uint64_t* base, int max);   // vt-d register pages, 0 = none
void UseHypervisor();                    // src/hyper owns them, calls from now on
void SetEnabled(bool on);
bool Enabled();

// sleep to ram: can the unit come back, and bring it back. no locks are held by anybody
// else then: containers are stopped.
bool CanSleep();
bool Resume();

// kurono.kld.iommutest=1: test-only canary op + checker process.
void SetTestMode(bool on);
bool TestMode();

// kurono.kld.iommu.native=1: test-only native NVMe read after translation
// is enabled, so a pass-through context bug cannot hide behind a quiet bus.
//
void SetNativeTest(bool on);
bool FlushCheck(); void SetFlushCheck(bool on);   // kurono.kld.iommu.flushcheck=1

// kurono.kld.iommuaw=39|48 forces the second-level width (if SAGAW supports
// it) so both table shapes are exercised. 0 = best supported.
void SetForcedAw(int bits);

// called for every KLD grant. finds the unit that covers bdf and turns it on,
// everything else behind it passes through. false = this device cannot be
// confined and must not be handed out.
bool EnsureOn(uint32_t bdf);

// put bdf in the container's own domain. family is for the log only.
bool Attach(uint64_t address_space, const char* family, uint32_t bdf);

// map/unmap one contiguous broker DMA allocation (iova == physical).
bool MapDma(uint64_t address_space, uint64_t phys, uint32_t pages);
void UnmapDma(uint64_t address_space, uint64_t phys, uint32_t pages);

// vm passthrough: map guest-physical iova -> host phys (iova != phys) in the
// domain Attach made for `address_space`, then FlushDomain once at the end.
//
bool MapIova(uint64_t address_space, uint64_t iova, uint64_t phys, uint32_t pages);
void FlushDomain(uint64_t address_space);

// device detached and blocked, invalidations completed, page tables freed.
// called by the broker after bus master off and msi off, before frame frees.
//
void ReleaseContainer(uint64_t address_space);

// a device that is never blocked because the screen is scanned out through it
//: a domain is opened first (with the dmar reserved ranges in it),
// filled, and only then the device moves over in one 16 byte write.
// SCREEN_SPACE is the key of the domain without any container.
constexpr uint64_t SCREEN_SPACE = 1;
bool OpenShared(uint64_t space, const char* name, uint32_t bdf);
bool MapScanout(uint64_t space, uint64_t phys, uint32_t pages);
bool MoveShared(uint64_t space, uint32_t bdf);
void CloseUnattached(uint64_t space);

// test-only: allocate/fill the canary and return its physical address.
//
bool TestCanary(uint64_t* phys);
void TestCheckEntry();

// drains the fault recording registers, rate limited, never panics.
void FaultPollEntry();

bool IsOn();

// what this machine can do. Usable: a container that needs a pci device may
// start (or protection was switched off by flag). Why: words for the user, under
// 64 characters, empty when there is nothing to say.
enum State { STATE_ON, STATE_READY, STATE_NONE, STATE_FAILED, STATE_FLAG_OFF, STATE_REPORT_ONLY };
State GetState();
bool Usable();
// no iommu, or none that works: drivers still run, with one notice, like on every
// other system. kurono.kld.iommu=strict leaves them off instead.
void SetStrict(bool on);
bool AllowUnprotected();
bool Unprotected();      // allowed, and this pc really has no protection to give
bool BarPolicyAllowed(); // bar_policy families need a working iommu, or the explicit rig switch
const char* Why();
void AppendReport(char* out, int cap);   // one line, "iommu ..."

// kurono.kld.iommu=report: read and log only. no unit is touched and no
// container gets a pci device.
void SetTurnOn(bool on);
void SetReportOnly(bool on);
bool ReportOnly();
bool ReportWanted();     // an amd cpu, or the flag
void ReportEntry();      // kernel process: the [iommu-report] block

// interrupt remapping: let one vector of a confined device through to one cpu.
// true with nothing to do when the unit has no remapping or the device no
// domain. revoke before the vector is used again.
bool IrqAllow(uint32_t bdf, uint32_t vector, uint32_t apic);
void IrqRevoke(uint32_t bdf, uint32_t vector);
bool RemapsIrqs();
bool TestEvent(uint32_t bdf, uint64_t addr);   // tests only: one made up fault through the real log

// number of 4 KiB mappings in the container's domain, -1 when it has none (rig/status).
int64_t MappedPages(uint64_t address_space);
// rig: number of fault records drained from the unit so far.
uint32_t FaultCount();

}  // namespace KldIommu

// end of file.
