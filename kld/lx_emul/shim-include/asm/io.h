// two independent asm/io.h seams behind macros: KLD_MMIO_SIM for the i2chid simulation and
// KLD_DRM_PORTIO for VGA port i/o via the broker. other families include the upstream header.

#ifndef KLD_LX_SHIM_ASM_IO_H
#define KLD_LX_SHIM_ASM_IO_H

#include_next <asm/io.h>

#ifdef KLD_MMIO_SIM
#include <linux/types.h>

u64 lx_mmio_read(const volatile void __iomem *addr, int size);
void lx_mmio_write(u64 val, volatile void __iomem *addr, int size);

// keep the upstream inline functions reachable before the names are claimed.
static inline u8 lx_raw_readb(const volatile void __iomem *a) { return readb(a); }
static inline u16 lx_raw_readw(const volatile void __iomem *a) { return readw(a); }
static inline u32 lx_raw_readl(const volatile void __iomem *a) { return readl(a); }
static inline u64 lx_raw_readq(const volatile void __iomem *a) { return readq(a); }
static inline void lx_raw_writeb(u8 v, volatile void __iomem *a) { writeb(v, a); }
static inline void lx_raw_writew(u16 v, volatile void __iomem *a) { writew(v, a); }
static inline void lx_raw_writel(u32 v, volatile void __iomem *a) { writel(v, a); }
static inline void lx_raw_writeq(u64 v, volatile void __iomem *a) { writeq(v, a); }
static inline u8 lx_raw_readb_relaxed(const volatile void __iomem *a) { return readb_relaxed(a); }
static inline u16 lx_raw_readw_relaxed(const volatile void __iomem *a) { return readw_relaxed(a); }
static inline u32 lx_raw_readl_relaxed(const volatile void __iomem *a) { return readl_relaxed(a); }
static inline u64 lx_raw_readq_relaxed(const volatile void __iomem *a) { return readq_relaxed(a); }
static inline void lx_raw_writeb_relaxed(u8 v, volatile void __iomem *a) { writeb_relaxed(v, a); }
static inline void lx_raw_writew_relaxed(u16 v, volatile void __iomem *a) { writew_relaxed(v, a); }
static inline void lx_raw_writel_relaxed(u32 v, volatile void __iomem *a) { writel_relaxed(v, a); }
static inline void lx_raw_writeq_relaxed(u64 v, volatile void __iomem *a) { writeq_relaxed(v, a); }
static inline u8 lx_raw_readb_raw(const volatile void __iomem *a) { return __raw_readb(a); }
static inline u16 lx_raw_readw_raw(const volatile void __iomem *a) { return __raw_readw(a); }
static inline u32 lx_raw_readl_raw(const volatile void __iomem *a) { return __raw_readl(a); }
static inline u64 lx_raw_readq_raw(const volatile void __iomem *a) { return __raw_readq(a); }
static inline void lx_raw_writeb_raw(u8 v, volatile void __iomem *a) { __raw_writeb(v, a); }
static inline void lx_raw_writew_raw(u16 v, volatile void __iomem *a) { __raw_writew(v, a); }
static inline void lx_raw_writel_raw(u32 v, volatile void __iomem *a) { __raw_writel(v, a); }
static inline void lx_raw_writeq_raw(u64 v, volatile void __iomem *a) { __raw_writeq(v, a); }

#undef readb
#undef readw
#undef readl
#undef readq
#undef writeb
#undef writew
#undef writel
#undef writeq
#undef readb_relaxed
#undef readw_relaxed
#undef readl_relaxed
#undef readq_relaxed
#undef writeb_relaxed
#undef writew_relaxed
#undef writel_relaxed
#undef writeq_relaxed
#undef __raw_readb
#undef __raw_readw
#undef __raw_readl
#undef __raw_readq
#undef __raw_writeb
#undef __raw_writew
#undef __raw_writel
#undef __raw_writeq

#define readb(a) ((u8)lx_mmio_read((a), 1))
#define readw(a) ((u16)lx_mmio_read((a), 2))
#define readl(a) ((u32)lx_mmio_read((a), 4))
#define readq(a) ((u64)lx_mmio_read((a), 8))
#define writeb(v, a) lx_mmio_write((u64)(u8)(v), (a), 1)
#define writew(v, a) lx_mmio_write((u64)(u16)(v), (a), 2)
#define writel(v, a) lx_mmio_write((u64)(u32)(v), (a), 4)
#define writeq(v, a) lx_mmio_write((u64)(v), (a), 8)
#define readb_relaxed(a) readb(a)
#define readw_relaxed(a) readw(a)
#define readl_relaxed(a) readl(a)
#define readq_relaxed(a) readq(a)
#define writeb_relaxed(v, a) writeb(v, a)
#define writew_relaxed(v, a) writew(v, a)
#define writel_relaxed(v, a) writel(v, a)
#define writeq_relaxed(v, a) writeq(v, a)
#define __raw_readb(a) readb(a)
#define __raw_readw(a) readw(a)
#define __raw_readl(a) readl(a)
#define __raw_readq(a) readq(a)
#define __raw_writeb(v, a) writeb(v, a)
#define __raw_writew(v, a) writew(v, a)
#define __raw_writel(v, a) writel(v, a)
#define __raw_writeq(v, a) writeq(v, a)
#ifdef KLD_MMIO_SIM_IOMAP
// the iomap accessors too (i915 reads gmd_id with ioread32 and writes ggtt
// ptes with iowrite32). separate switch so the i2chid family is unchanged.
//
#define ioread8(a)      ((u8)lx_mmio_read((a), 1))
#define ioread16(a)     ((u16)lx_mmio_read((a), 2))
#define ioread32(a)     ((u32)lx_mmio_read((a), 4))
#define ioread64(a)     ((u64)lx_mmio_read((a), 8))
#define iowrite8(v, a)  lx_mmio_write((u64)(u8)(v), (a), 1)
#define iowrite16(v, a) lx_mmio_write((u64)(u16)(v), (a), 2)
#define iowrite32(v, a) lx_mmio_write((u64)(u32)(v), (a), 4)
#define iowrite64(v, a) lx_mmio_write((u64)(v), (a), 8)
#endif /* KLD_MMIO_SIM_IOMAP */
#endif /* KLD_MMIO_SIM */

// KLD_DRM_PORTIO lets ring 3 do legacy VGA in/out through the broker. only a display grant with
// legacy_vga=1 and VGA decoding, or the boot flag, is routed; otherwise out is dropped and in
// reads 0xff. MMIO is untouched.
#ifdef KLD_DRM_PORTIO
#ifndef __ASSEMBLY__
void lx_drm_port_out(unsigned int port, unsigned int width, unsigned int val);
unsigned int lx_drm_port_in(unsigned int port, unsigned int width);

#undef inb
#undef inw
#undef inl
#undef outb
#undef outw
#undef outl
#undef outb_p
#undef outw_p
#undef outl_p
#undef inb_p
#undef inw_p
#undef inl_p

#define inb(p)          ((u8)lx_drm_port_in((unsigned int)(p), 1))
#define inw(p)          ((u16)lx_drm_port_in((unsigned int)(p), 2))
#define inl(p)          ((u32)lx_drm_port_in((unsigned int)(p), 4))
#define outb(v, p)      lx_drm_port_out((unsigned int)(p), 1, (unsigned int)(v))
#define outw(v, p)      lx_drm_port_out((unsigned int)(p), 2, (unsigned int)(v))
#define outl(v, p)      lx_drm_port_out((unsigned int)(p), 4, (unsigned int)(v))
#define inb_p(p)        inb(p)
#define inw_p(p)        inw(p)
#define inl_p(p)        inl(p)
#define outb_p(v, p)    outb((v), (p))
#define outw_p(v, p)    outw((v), (p))
#define outl_p(v, p)    outl((v), (p))
#endif
#endif /* KLD_DRM_PORTIO */

// KLD_PHYS_BUS makes virt_to_phys return the broker's bus address. inline __pa() returns the VA
// because the container has no identity map, wrong for a device. only virtio-net opts in.
#ifdef KLD_PHYS_BUS
#ifndef __ASSEMBLY__
unsigned long lx_phys_bus(unsigned long va);
#undef virt_to_phys
#define virt_to_phys(addr) ((phys_addr_t)lx_phys_bus((unsigned long)(addr)))
// the non-DMA virtio path builds descriptors from page_to_phys, so that maps an
// arena page to its bus address too. it does not rescue a transitional QEMU virtio-net.
#undef page_to_phys
#define page_to_phys(page) ((dma_addr_t)lx_phys_bus((unsigned long)page_address(page)))
#endif
#endif /* KLD_PHYS_BUS */

#endif
// end of file.
