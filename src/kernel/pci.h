#pragma once
//  kurono os - pci configuration space access
//  standard x86 pci via i/o ports 0xcf8 / 0xcfc
#include "types.h"
#include "io.h"
#include "../proc/spinlock.h"

#define PCI_CONFIG_ADDR  0xCF8
#define PCI_CONFIG_DATA  0xCFC

class PCI {
public:
    // the one irq-safe lock around every 0xcf8 address + 0xcfc data pair
    static Spinlock& ConfigLock();
    static void BootTestEntry();   // kurono.pcitest=1: two cpus read different config dwords

    static inline uint32_t MakeAddr(uint8_t bus, uint8_t dev, uint8_t func, uint8_t offset) {
        return (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
               ((uint32_t)func << 8) | (offset & 0xFC);
    }

    // raw forms: addr is the full 0xcf8 value; its low two bits pick the byte or
    // word inside the data port (needed by the byte/word pci config reads).
    // a test guest's machine has one bus: reads past it answer like an empty slot, without
    // asking the hypervisor 60000 times per scan. 255 = every bus, as always
    static inline uint8_t g_last_bus = 255;
    static inline void SetLastBus(uint8_t b) { g_last_bus = b; }
    static inline uint32_t Read32Raw(uint32_t addr) {
        if (((addr >> 16) & 0xFF) > g_last_bus) return 0xFFFFFFFFu;
        SpinLockGuard g(ConfigLock());
        outl(PCI_CONFIG_ADDR, addr & ~3u);
        return inl(PCI_CONFIG_DATA);
    }
    static inline void Write32Raw(uint32_t addr, uint32_t val) {
        SpinLockGuard g(ConfigLock());
        outl(PCI_CONFIG_ADDR, addr & ~3u);
        outl(PCI_CONFIG_DATA, val);
    }
    static inline uint16_t Read16Raw(uint32_t addr) {
        SpinLockGuard g(ConfigLock());
        outl(PCI_CONFIG_ADDR, addr & ~3u);
        return inw((uint16_t)(PCI_CONFIG_DATA + (addr & 2u)));
    }
    static inline void Write16Raw(uint32_t addr, uint16_t val) {
        SpinLockGuard g(ConfigLock());
        outl(PCI_CONFIG_ADDR, addr & ~3u);
        outw((uint16_t)(PCI_CONFIG_DATA + (addr & 2u)), val);
    }
    static inline uint8_t Read8Raw(uint32_t addr) {
        SpinLockGuard g(ConfigLock());
        outl(PCI_CONFIG_ADDR, addr & ~3u);
        return inb((uint16_t)(PCI_CONFIG_DATA + (addr & 3u)));
    }
    static inline void Write8Raw(uint32_t addr, uint8_t val) {
        SpinLockGuard g(ConfigLock());
        outl(PCI_CONFIG_ADDR, addr & ~3u);
        outb((uint16_t)(PCI_CONFIG_DATA + (addr & 3u)), val);
    }

    static inline uint32_t Read32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t offset) {
        return Read32Raw(MakeAddr(bus, dev, func, offset));
    }

    static inline void Write32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t offset, uint32_t val) {
        Write32Raw(MakeAddr(bus, dev, func, offset), val);
    }

    static inline uint16_t Read16(uint8_t bus, uint8_t dev, uint8_t func, uint8_t offset) {
        uint32_t val = Read32(bus, dev, func, offset & 0xFC);
        return (val >> ((offset & 2) * 8)) & 0xFFFF;
    }

    static inline uint8_t Read8(uint8_t bus, uint8_t dev, uint8_t func, uint8_t offset) {
        uint32_t val = Read32(bus, dev, func, offset & 0xFC);
        return (val >> ((offset & 3) * 8)) & 0xFF;
    }

    static inline uint16_t GetVendor(uint8_t bus, uint8_t dev, uint8_t func) {
        return Read16(bus, dev, func, 0x00);
    }

    static inline uint16_t GetDevice(uint8_t bus, uint8_t dev, uint8_t func) {
        return Read16(bus, dev, func, 0x02);
    }

    static inline uint32_t GetClassCode(uint8_t bus, uint8_t dev, uint8_t func) {
        return Read32(bus, dev, func, 0x08) >> 8; // class:subclass:progif
    }

    static inline uint32_t GetBAR(uint8_t bus, uint8_t dev, uint8_t func, int bar) {
        return Read32(bus, dev, func, 0x10 + bar * 4);
    }

    static inline void EnableBusMaster(uint8_t bus, uint8_t dev, uint8_t func) {
        uint16_t cmd = Read16(bus, dev, func, 0x04);
        cmd |= (1 << 2) | (1 << 1); // bus master + memory space
        Write32(bus, dev, func, 0x04, cmd);
    }
};
