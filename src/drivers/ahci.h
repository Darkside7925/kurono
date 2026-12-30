#pragma once
#include "../kernel/types.h"

// ahci / sata block driver. each attached port is registered with BlockDev, so the partition scanner,
// the ext4 and fat32 mounts (which take a part_offset) and everything else built on the registry work
// on sata with no change.

constexpr int AHCI_MAX_PORTS = 32;

struct AhciPortInfo {
    bool     present;
    int      port;              // hba port index
    uint64_t sectors;
    uint32_t sector_size;
    char     model[48];         // from ata identify, byte-swapped
    char     serial[24];
};

class Ahci {
public:
    // probe pci for an ahci controller (class 01:06:01), map its abar, reset it,
    // and bring up every port with a device attached. registers each with
    // BlockDev. safe to call twice. returns true if at least one disk came up.
    //
    static bool Init();

    // the real init body. must run inside KDF::Start's guarded context, because
    // KDF::MapMMIO attributes the mapping to the *active* driver and returns
    // null when there isn't one - calling it straight from Init() fails with
    // "MapMMIO(abar) failed" even though the pci probe found the controller.
    // public only so KDF::RegisterDriver can take its address.
    static bool KdfInit();

    static bool IsDetected();
    // true when the controller is qemu's ich9-ahci (8086:2922, subsystem
    // 1af4:1100): the only controller the direct-dma path defaults on for. (ahci-perf)
    static bool IsQemu();
    // panic path: a port lock held by a halted cpu is waited on for a bound,
    // then taken over (the nvme IoQueueGuard rule). (ahci-perf)
    static void SetPanicIo(bool on);
    static int  GetPortCount();
    static AhciPortInfo* GetPort(int idx);

    // lba read/write. `count` is in sectors. these block until the command
    // completes or the port reports an error; there is no irq path yet, which is
    // fine for a rescue tool but would need revisiting for throughput.
    static bool Read(int port, uint64_t lba, uint32_t count, void* buf);
    static bool Write(int port, uint64_t lba, uint32_t count, const void* buf);
    // the one range one install may write on this port outside Kurono: the shared
    // ESP (installer_disk.cpp), the same narrow lift nvme has. end <= lo clears.
    static void SetEspWindow(int port, uint64_t lo, uint64_t end);
    // rescan the other-systems table after a gpt repair
    static void RescanForeign(int port);
    static bool Flush(int port);
    static bool NoData(int port, uint8_t command);
    static void SleepStop();    // system/suspend.cpp: like NVMe::SleepStop
    static void SleepStart();

private:
    static bool ProbePci(uint64_t* abar_out, uint8_t* bus, uint8_t* dev, uint8_t* fn);
    static bool PortReset(int port);
public:
    // after a command that failed or ran out of time: without it every later command failed too
    static void Recover(int port);
private:
    static bool PortIdentify(int port, AhciPortInfo* info);
    static int  FindFreeSlot(int port);
    static bool RunCommand(int port, int slot, bool slow = false);

    static volatile uint8_t* s_abar;
    static AhciPortInfo      s_ports[AHCI_MAX_PORTS];
    static int               s_port_count;
    static bool              s_detected;
};

// end of file.
