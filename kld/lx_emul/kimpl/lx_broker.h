// KLD broker ABI, container side. MUST stay in lockstep with
// src/kernel/kld_broker.h - these constants are the wire format.
// end

#ifndef KLD_LX_BROKER_H
#define KLD_LX_BROKER_H

#define LX_SYS_KLD_CALL        0x4B4C4442ul   /* "KLDB" */

#define LX_KLD_OP_PCI_FIND      0x0001u
#define LX_KLD_OP_PCI_CFG_READ  0x0002u
#define LX_KLD_OP_PCI_CFG_WRITE 0x0003u
#define LX_KLD_OP_PCI_BAR       0x0004u
#define LX_KLD_OP_PCI_ENABLE    0x0005u
#define LX_KLD_OP_PCI_BAR_SIZE  0x0006u
#define LX_KLD_OP_PCI_DISABLE   0x0007u
#define LX_KLD_OP_STATUS        0x0010u
#define LX_KLD_OP_RELEASE       0x0011u
#define LX_KLD_OP_MAP_BAR       0x0020u
#define LX_KLD_OP_DMA_ALLOC     0x0021u
#define LX_KLD_OP_DMA_FREE      0x0022u
#define LX_KLD_OP_DMA_ALIAS     0x0023u
#define LX_KLD_OP_DMA_UNALIAS   0x0024u
#define LX_KLD_OP_PORT_IN       0x0025u
#define LX_KLD_OP_PORT_OUT      0x0026u
#define LX_KLD_OP_OPREGION_MAP  0x0027u
#define LX_KLD_OP_HOST_CFG_READ 0x0028u
#define LX_KLD_OP_GT_WRITE      0x0029u
#define LX_KLD_OP_DISPLAY_ATTACH 0x0080u
#define LX_KLD_OP_DISPLAY_MODES  0x0081u
#define LX_KLD_OP_DISPLAY_DONE   0x0082u
#define LX_KLD_OP_DISPLAY_HOTPLUG 0x0083u
#define LX_KLD_OP_DISPLAY_ERROR  0x0084u
#define LX_KLD_OP_DISPLAY_DETACH 0x0085u
#define LX_KLD_OP_IRQ_PAGE      0x0030u
#define LX_KLD_OP_MSI_ALLOC     0x0031u
#define LX_KLD_OP_MSI_FREE      0x0032u
#define LX_KLD_OP_MSIX_ALLOC    0x0033u
#define LX_KLD_OP_MSIX_FREE     0x0034u
#define LX_KLD_OP_MSIX_COUNT    0x0035u
#define LX_KLD_OP_IRQ_LINE_ATTACH 0x0036u
#define LX_KLD_OP_IRQ_LINE_UNMASK 0x0037u
#define LX_KLD_OP_IRQ_LINE_DETACH 0x0038u
#define LX_KLD_OP_PLAT_MAP      0x0039u

// line-irq flags, must match src/kernel/kld_ioapic.h.
#define LX_LINE_LEVEL      1u
#define LX_LINE_ACTIVE_LOW 2u
#define LX_LINE_SHARED     4u
#define LX_LINE_ISA        8u
#define LX_LINE_DEFAULT    16u
#define LX_KLD_OP_HEARTBEAT     0x003Au
/* usb bridge (btusb): src/drivers/usb_bridge.h */
// bluetooth manager: take a command line, post an event line.
#define LX_KLD_OP_BT_CMD        0x0094u
#define LX_KLD_OP_BT_EVENT      0x0095u
#define LX_KLD_OP_BT_KEY_READ   0x0096u
#define LX_KLD_OP_BT_KEY_WRITE  0x0097u
#define LX_KLD_OP_USB_OPEN      0x0090u
#define LX_KLD_OP_USB_SUBMIT    0x0091u
#define LX_KLD_OP_USB_REAP      0x0092u
#define LX_KLD_OP_USB_CANCEL    0x0093u
#define LX_KLD_OP_NET_ATTACH    0x0040u
#define LX_KLD_OP_NET_CARRIER   0x0041u
#define LX_KLD_OP_NET_RX_KICK   0x0042u
#define LX_KLD_OP_NET_TICK      0x0043u
/* audio bridge: the container's ALSA PCM becomes Kurono's AudioServer backend.
 * must match KldAudio:: in src/kernel/kld_audio.h. */
#define LX_KLD_OP_AUDIO_ATTACH  0x0044u
#define LX_KLD_OP_AUDIO_KICK    0x0045u
#define LX_AUDIO_MAGIC       0x4B4C4131u   /* "KLA1" */
#define LX_AUDIO_SLOTS       64u
#define LX_AUDIO_SLOT_BYTES  4096u
#define LX_AUDIO_PAGES       (1u + LX_AUDIO_SLOTS * LX_AUDIO_SLOT_BYTES / 4096u)
struct lx_audio_ring {
    unsigned int magic;
    unsigned int slots, slot_bytes;
    unsigned int rate, channels, fmt;
    volatile unsigned int prod;      /* kernel writes */
    volatile unsigned int cons;      /* container writes */
    volatile unsigned int doorbell;
    volatile unsigned int drops;
    volatile unsigned int played;
    unsigned int pad;
};
#define LX_KLD_OP_DISK_ATTACH   0x0048u   /* block class: shared request ring */
#define LX_KLD_OP_TSC_HZ        0x0058u   /* N1b: TSC Hz, same clock as the kernel */
#define LX_KLD_OP_INPUT_POINTER 0x0070u
// usb HID keyboard bridge: a0..a3 = the first 4 bytes of a boot keyboard report.
#define LX_KLD_OP_INPUT_KEY     0x0071u
// usb HID tablet (absolute pointer) bridge: a0=x, a1=y (logical 0..0x7FFF),
// a2=button bits (bit0 left, bit1 right, bit2 middle). the kernel hands the
// same sample to its native Mouse::ProcessUSBAbsReport.
#define LX_KLD_OP_INPUT_ABS     0x0072u
// a struct tp_wire (input/tp_wire.h): one raw touchpad report
#define LX_KLD_OP_INPUT_TOUCH   0x0073u
// the acpi container's table/hardware reads (kld-acpi broker mode).
#define LX_KLD_OP_ACPI_RSDP_READ 0x0050u
#define LX_KLD_OP_ACPI_MAP_PHYS  0x0051u
#define LX_KLD_OP_ACPI_PORT_IN   0x0052u
#define LX_KLD_OP_ACPI_PORT_OUT  0x0053u
#define LX_KLD_OP_ACPI_PCI_READ  0x0054u
#define LX_KLD_OP_ACPI_PCI_WRITE 0x0055u
#define LX_KLD_OP_ACPI_EVENT     0x0056u
#define LX_KLD_OP_TEST_CANARY   0x0060u   /* kurono.kld.iommutest=1 only */

// shared packet ring geometry: must match KldNet:: in kld_broker.h.
#define LX_NET_MAGIC      0x4B4C4E31u
// 256 both ways (was 64/128). the counts in use come from the ring header the kernel writes,
// so a new container also runs on an older kernel.
#define LX_NET_TX_SLOTS   256u
#define LX_NET_RX_SLOTS   256u
#define LX_NET_SLOT_BYTES 2048u
#define LX_NET_PAGES      (1u + (LX_NET_TX_SLOTS + LX_NET_RX_SLOTS) * LX_NET_SLOT_BYTES / 4096u)

struct lx_net_ring {
    unsigned int magic;
    unsigned int tx_slots, rx_slots, slot_bytes;
    volatile unsigned int tx_prod;
    volatile unsigned int tx_cons;
    volatile unsigned int rx_prod;
    volatile unsigned int rx_cons;
    volatile unsigned int tx_doorbell;
    volatile unsigned int rx_drops;
    volatile unsigned int tx_drops;
    unsigned int early_kick;   /* kick rx after this many frames, 0 = only after a poll */
    /* then tx_len[tx_slots] u16, rx_len[rx_slots] u16, rx_tsc[rx_slots] u64 */
};
_Static_assert(sizeof(struct lx_net_ring) == 48, "lx net ring header");
_Static_assert(48 + LX_NET_TX_SLOTS * 2 + LX_NET_RX_SLOTS * 10 + 8 <= 4096, "lx net ring header page");

// shared block request ring geometry: must match KldDisk:: in kld_broker.h.
// one request slot + a 64 KiB data window.
#define LX_DISK_MAGIC      0x4B4C4431u
#define LX_DISK_DATA_PAGES 16u
#define LX_DISK_PAGES      (1u + LX_DISK_DATA_PAGES)

struct lx_disk_ring {
    unsigned int magic;
    unsigned int sector_size;
    unsigned long long capacity_sectors;
    volatile unsigned int req_seq;    /* kernel writes (post) */
    volatile unsigned int req_op;     /* 0 read, 1 write, 2 flush */
    volatile unsigned long long req_lba;
    volatile unsigned int req_count;
    volatile unsigned int req_bytes;
    volatile unsigned int done_seq;   /* container writes = req_seq when done */
    volatile int status;
    unsigned int data_pages;
    unsigned int pad0;
};

long lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1,
                    unsigned long a2, unsigned long a3);
int  lx_broker_available(void);
// --kld-ids / --kld-fw run the family on the host: no broker exists, so every
// call answers -ENOSYS without a syscall (and is not counted).
void lx_broker_set_host_mode(int on);
long lx_broker_pci_find(unsigned int vendor, unsigned int device, unsigned int skip);
long lx_broker_cfg_read(unsigned int bdf, unsigned int off, unsigned int width);
long lx_broker_cfg_write(unsigned int bdf, unsigned int off, unsigned int width,
                         unsigned int val);
long lx_broker_bar(unsigned int bdf, unsigned int idx);
long lx_broker_bar_size(unsigned int bdf, unsigned int idx);
long lx_broker_enable(unsigned int bdf);
long lx_broker_disable(unsigned int bdf);
long lx_broker_test_canary(void);

#endif
// end of file.
