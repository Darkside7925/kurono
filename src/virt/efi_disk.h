//  kurono os - a copy-on-write disk for the installed Linux's EFI files
//  ("My Linux", virt/ownlinux.cpp).
//
//  the guest gets a disk of its own for /boot/efi, backed by small root files
//  on KURONO (base8 + 000, 001, ...; 1 MiB chunks, chunk 0 holds the map):
//  reads fall through to the real EFI partition (read only), every write lands
//  in those files. the real EFI partition is never written.
#pragma once
#include "../kernel/types.h"

namespace EfiDisk {
    enum { OPEN_OK = 0, OPEN_IO = 1, OPEN_FULL = 2, OPEN_BAD = 3 };
    // open or create the overlay over [base_lba, base_lba+base_lbas). base8 is
    // the 8 character root name prefix ("OWN07EFI"). the base is only read.
    int  Open(uint64_t base_lba, uint64_t base_lbas, const char* base8, char* msg, int cap);
    bool Active();
    uint64_t Sectors();
    bool Rw(bool wr, uint64_t sec, uint32_t n, uint8_t* buf);
    bool Flush();
    void Close();
    // the overlay exists (settings): bytes in use (slots * block size)
    bool Probe(const char* base8, uint64_t* bytes);
    int  Discard(const char* base8);
}
// end of file.
