#pragma once
// kurono os: on-demand assets. the big optional payloads (alpine guest, recovery tools, ffmpeg,
// kpython, the kld e1000e driver, demo videos) live as root files on the KURONO fat32 partition, next
// to FIREFOX.TAR. each one loads the first time something asks for its data. a build with
// KURONO_EMBED_ALL=1 links them in and uses the linked copy.
#include "../kernel/types.h"

namespace KAsset {
    // true if the asset is linked in or present on the partition (cheap: a
    // directory lookup, cached; never reads the payload).
    bool Has(const char* name83, const uint8_t* emb_start, const uint8_t* emb_end);
    // the payload, loading it from the partition once if needed. nullptr if
    // missing or out of memory.
    const uint8_t* Data(const char* name83, const uint8_t* emb_start, const uint8_t* emb_end);
    // payload size in bytes (0 if missing).
    uint32_t Size(const char* name83, const uint8_t* emb_start, const uint8_t* emb_end);
    // true only when the payload is linked into this kernel (no disk read)
    inline bool Linked(const uint8_t* s, const uint8_t* e) { return s && e && e > s; }
    // drop a loaded payload once nothing needs it any more (e.g. after unpacking)
    void Release(const char* name83);
    // the root file was rewritten (the linux setup): drop the loaded copy and
    // the cached size so the next use reads the new one. nothing may hold the
    // old data pointer (no vm running on it).
    void Forget(const char* name83);
    // make sure a vfs path holds the asset, loading it on first use; the file
    // references the loaded buffer (no copy). false if unavailable.
    // when the payload is not linked the file is a lazy kvfs node backed by the
    // KURONO root file (KVFS::WriteRootLazyFile): nothing is read until something
    // opens, execs or maps it, and nothing stays loaded after.
    bool EnsureVfsFile(const char* path, const char* name83, const uint8_t* emb_start, const uint8_t* emb_end);
    // kurono.kasset.lazy=0: EnsureVfsFile loads the whole pack file into ram at
    // registration and borrows it (the behaviour before the lazy nodes).
    void SetLazy(bool on);
    bool LazyOn();
    // delivery: if the payload is linked but missing from the KURONO root, write
    // it there (8.3 name) so a later pack-only build finds it. keeps the default
    // image self-contained and lets a fresh stick become pack-complete after one
    // boot. a pack-only build has no linked copy and is a no-op here.
    bool Deliver(const char* name83, const uint8_t* emb_start, const uint8_t* emb_end);
}

// end of file.
