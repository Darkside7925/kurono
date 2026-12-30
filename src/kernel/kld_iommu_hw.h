// the two hardware halves behind kld_iommu.h: kld_iommu_vtd.cpp (acpi DMAR)
// and kld_iommu_amd.cpp (acpi IVRS). who gets which domain, what is mapped in
// it, teardown and the tests live in kld_iommu.cpp; a half only knows its
// registers, its tables and its page table entry format.
#pragma once

#include "types.h"
#include "../proc/spinlock.h"

namespace KldIommu {

struct HwOps {
    const char* name;            // "vt-d", "amd-vi"
    // parses its acpi table (whole table, length checked). true when at least
    // one unit is in it.
    bool (*Parse)(const uint8_t* table, uint32_t len);
    // turns the unit that covers bdf on; everything else on that unit passes
    // through. called without DomainLock.
    bool (*Enable)(uint32_t bdf);
    // is bdf behind a unit that is on
    bool (*Covered)(uint32_t bdf);
    // may this device have a domain of its own (nullptr = yes, else why not)
    const char* (*Refuse)(uint32_t bdf);

    // page tables: `levels` tables down to 4 KiB pages, 512 entries of 8 bytes,
    // bit 0 = present. level 1 is the table that holds the 4 KiB leaves.
    int      (*Levels)();
    uint64_t (*TableEntry)(uint64_t phys, int level);   // entry in a level `level` table, points to level - 1
    uint64_t (*LeafEntry)(uint64_t phys, int level, uint32_t prot);
    bool     (*IsLeaf)(uint64_t entry, int level);
    void     (*FlushMem)(uint64_t phys, uint64_t bytes);

    // device entries. all with DomainLock held. SetDevice blocks the device
    // while its entry changes, SetDeviceLive changes it in one write.
    void (*SetDevice)(uint32_t bdf, uint64_t root, uint16_t did);
    void (*SetDeviceLive)(uint32_t bdf, uint64_t root, uint16_t did);
    void (*BlockDevice)(uint32_t bdf, uint16_t did);
    bool (*DeviceBlocked)(uint32_t bdf);
    void (*FlushDomain)(uint16_t did);

    // the i-th range the firmware says bdf must always reach. shared = the
    // device keeps working for the kernel too (OpenShared). end is exclusive.
    // false = no more.
    bool (*Reserved)(uint32_t bdf, bool shared, int i, uint64_t* base, uint64_t* end, uint32_t* prot);
    // the requester id bdf uses on the bus, as a bdf
    uint32_t (*Requester)(uint32_t bdf);

    // interrupt remapping. nullptr = this half has none.
    bool (*IrqAllow)(uint32_t bdf, uint32_t vector, uint32_t apic);
    void (*IrqRevoke)(uint32_t bdf, uint32_t vector);
    // calls ReportFault for what the hardware recorded
    void (*Drain)();
    // the [iommu-report] lines of this half; reads registers only. live = the
    // second look, after the containers started.
    void (*Describe)(bool live);
    bool (*TestEvent)(uint32_t bdf, uint64_t addr);   // tests only, may be null
    // after sleep to ram the unit is off and its tables are still in memory: on again
    // with the same ones. nullptr = this half cannot, so the machine does not sleep.
    bool (*Resume)();
    // set when somebody else owns the tables (kld_iommu_hyper.cpp): then a domain's root is
    // its number and nothing of the table functions above is used.
    uint32_t (*MapRun)(uint16_t did, uint64_t iova, uint64_t phys, uint32_t pages, uint32_t prot);   // -> pages done
    uint32_t (*UnmapRun)(uint16_t did, uint64_t iova, uint32_t pages);
    void (*CloseDomain)(uint16_t did);
};

constexpr uint32_t PROT_R = 1, PROT_W = 2;

extern const HwOps g_vtd_ops;
extern const HwOps g_amd_ops;
extern const HwOps g_hyper_ops;

// kld_iommu.cpp, for the halves
extern Spinlock g_dom_lock;
int VtdUnitBases(uint64_t* base, int max);
uint64_t AllocPage();                    // zeroed, identity reachable, 0 = none
bool MapMmio(uint64_t base, uint64_t bytes);
void ReportFault(uint32_t bdf, uint64_t addr, uint32_t reason, const char* text);
int  ForcedLevels();                     // kurono.kld.iommuaw: 0 = best, 3 = 39 bit, 4 = 48 bit
void Log(const char* s);
void LogDec(uint32_t v);
void LogHex(uint64_t v);
void LogBdf(uint32_t bdf);

inline uint16_t BdfToRid(uint32_t bdf) {
    return (uint16_t)((((bdf >> 16) & 0xFFu) << 8) | (((bdf >> 8) & 0x1Fu) << 3) | (bdf & 7u));
}
inline uint32_t RidToBdf(uint16_t rid) {
    return ((uint32_t)(rid >> 8) << 16) | ((uint32_t)((rid >> 3) & 0x1F) << 8) | (rid & 7u);
}

}  // namespace KldIommu

// end of file.
