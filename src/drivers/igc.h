#pragma once
// intel igc and igb ethernet driver, ported from linux. one shared single-queue
// tx/rx path, polled with no interrupts, and the nvm is never written.

#include "../kernel/types.h"

// received packet callback (same shape as E1000_PacketHandler)
typedef void (*Igc_PacketHandler)(const uint8_t* data, uint16_t length);

class Igc {
public:
    static bool Init();           // scan pci, bring up under kdf, program rings
    static bool IsDetected();     // bound to an i225/i226/82576?
    static bool IsLinkUp();       // STATUS.LU, read live every call
    static void GetMAC(uint8_t mac[6]);
    static bool Send(const uint8_t* data, uint16_t length);
    static void Poll();           // drain rx, reclaim tx, track link changes
    static void SetPacketHandler(Igc_PacketHandler handler);

    static uint32_t GetTxCount();
    static uint32_t GetRxCount();
    static uint32_t GetTxBytes();
    static uint32_t GetRxBytes();
    static uint32_t GetRxMissed();

    // stop the rings, reset the mac and bring everything back up again via kdf,
    // keeping the mmio/dma mappings and the packet handler.
    static bool Restart();
    static int  Status(char* out, int mx);          // human readable summary
    static void RegisterShellCommands();            // `nic` command

    static bool KdfInit();        // kdf init entry (public so it can be a plain fn ptr)
};
// end of file.
